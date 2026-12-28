/* SPDX-License-Identifier: GPL-2.0-or-later */
package com.obsproject.studio;

import android.app.Activity;
import android.content.Context;
import android.content.ContextWrapper;
import android.graphics.SurfaceTexture;
import android.os.Build;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.Looper;
import android.util.Log;
import android.view.Display;
import android.view.FrameMetrics;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.TextureView;
import android.view.View;
import android.view.ViewGroup;
import android.view.ViewParent;
import android.view.Window;
import android.view.WindowManager;

import java.util.ArrayDeque;
import java.util.Collections;
import java.util.LinkedHashMap;
import java.util.Locale;
import java.util.Map;
import java.util.Set;
import java.util.TreeSet;
import java.util.WeakHashMap;

/** An OBS render target in the owning QtWindow's normal Android view hierarchy. */
public final class ObsDisplayHost implements TextureView.SurfaceTextureListener, SurfaceHolder.Callback {
    private static final Handler ui = new Handler(Looper.getMainLooper());
    private static final WeakHashMap<View, float[]> rawTouchByView = new WeakHashMap<>();

    private static final String LOG_TAG = "OBS-display";
    private static final long STATS_WINDOW_NS = 5_000_000_000L;
    private static final long STATS_REFRESH_NS = 1_000_000_000L;
    private static final long STATS_ATTACH_RETRY_NS = 1_000_000_000L;
    private static final long FRAME_GAP_12MS_NS = 12_000_000L;
    private static final long FRAME_GAP_20MS_NS = 20_000_000L;
    private static final long FRAME_SLOW_8_33MS_NS = 8_330_000L;
    private static final long FRAME_SLOW_16_67MS_NS = 16_670_000L;
    /** Bounded wait for the Qt/OBS side to destroy the EGL swapchain in surfaceDestroyed(). */
    private static final long SURFACE_DESTROY_WAIT_NS = 1_000_000_000L;
    /** Display role matching OBSAndroidDisplayRole in OBSAndroidDisplay.hpp. */
    public static final int ROLE_MAIN_EMBEDDED = 0;
    public static final int ROLE_FLOATING_WINDOW = 1;
    public static final int ROLE_DIALOG_EMBEDDED = 2;

    private static volatile boolean displayStatsEnabled;
    private static volatile long displayStatsNextCheckNs;
    /** Tracks OBS video display SurfaceViews so UI refresh-rate votes never force video SurfaceViews. */
    private static final Set<SurfaceView> videoSurfaceViews = Collections.newSetFromMap(new WeakHashMap<>());

    private static final WeakHashMap<Window, Boolean> windowContainerLogged = new WeakHashMap<>();
    private static final WeakHashMap<Window, FrameMetricsSession> frameMetricSessions = new WeakHashMap<>();

    /** Observe raw physical screen touch coordinates per View without intercepting Qt events. */
    public static void attachRawTouchTracker(final View view) {
        if (view == null)
            return;
        ui.post(() -> view.setOnTouchListener((v, ev) -> {
            if (ev != null) {
                synchronized (rawTouchByView) {
                    float[] xy = rawTouchByView.get(v);
                    if (xy == null) {
                        xy = new float[] { Float.NaN, Float.NaN };
                        rawTouchByView.put(v, xy);
                    }
                    xy[0] = ev.getRawX();
                    xy[1] = ev.getRawY();
                }
            }
            return false;
        }));
    }

    public static float getLastRawX(final View view) {
        if (view == null)
            return Float.NaN;
        synchronized (rawTouchByView) {
            final float[] xy = rawTouchByView.get(view);
            return xy != null ? xy[0] : Float.NaN;
        }
    }

    public static float getLastRawY(final View view) {
        if (view == null)
            return Float.NaN;
        synchronized (rawTouchByView) {
            final float[] xy = rawTouchByView.get(view);
            return xy != null ? xy[1] : Float.NaN;
        }
    }

    /** Returns true if both views share a ViewGroup parent and viewA is stacked above viewB. */
    public static boolean isViewStackedAbove(final View viewA, final View viewB) {
        if (viewA == null || viewB == null || viewA == viewB)
            return false;
        final ViewParent parentA = viewA.getParent();
        if (!(parentA instanceof ViewGroup) || parentA != viewB.getParent())
            return false;
        final ViewGroup group = (ViewGroup) parentA;
        final int idxA = group.indexOfChild(viewA);
        final int idxB = group.indexOfChild(viewB);
        return idxA >= 0 && idxB >= 0 && idxA > idxB;
    }

    /** Checks view stacking order on the Android UI thread and posts the result asynchronously. */
    public static void checkViewStackedAboveAsync(final View viewA, final View viewB, final long requestId) {
        if (viewA == null || viewB == null || viewA == viewB) {
            nativeViewOrderResult(requestId, false);
            return;
        }
        ui.post(() -> nativeViewOrderResult(requestId, isViewStackedAbove(viewA, viewB)));
    }

    private static boolean refreshDisplayStatsEnabled() {
        final long now = System.nanoTime();
        if (now < displayStatsNextCheckNs)
            return displayStatsEnabled;
        displayStatsNextCheckNs = now + STATS_REFRESH_NS;
        boolean enabled = "1".equals(readSystemProperty("debug.obs.display_stats"));
        if (!enabled) {
            final String env = System.getenv("OBS_ANDROID_DISPLAY_DIAGNOSTICS");
            enabled = "1".equals(env);
        }
        displayStatsEnabled = enabled;
        return enabled;
    }

    static String readSystemProperty(final String key) {
        try {
            Class<?> cls = Class.forName("android.os.SystemProperties");
            java.lang.reflect.Method get = cls.getMethod("get", String.class, String.class);
            Object result = get.invoke(null, key, "");
            if (result instanceof String) {
                String value = (String) result;
                if (!value.isEmpty())
                    return value;
            }
        } catch (Throwable ignored) {
        }
        try {
            String value = nativeGetSystemProperty(key);
            if (value != null)
                return value;
        } catch (Throwable ignored) {
        }
        return "";
    }

    private static Activity findActivity(final Context context) {
        Context ctx = context;
        while (ctx instanceof ContextWrapper) {
            if (ctx instanceof Activity)
                return (Activity) ctx;
            ctx = ((ContextWrapper) ctx).getBaseContext();
        }
        return null;
    }

    private static String fmtMs(final double ms) {
        return String.format(Locale.US, "%.2f", ms);
    }

    private static void logWindowContainerOnce(final Window window, final ViewGroup parent) {
        if (window == null || parent == null)
            return;
        synchronized (windowContainerLogged) {
            if (windowContainerLogged.containsKey(window))
                return;
            windowContainerLogged.put(window, Boolean.TRUE);
        }
        final StringBuilder chain = new StringBuilder();
        View v = parent;
        while (v != null) {
            if (chain.length() > 0)
                chain.append(" <- ");
            chain.append(v.getClass().getName());
            final ViewParent vp = v.getParent();
            v = (vp instanceof View) ? (View) vp : null;
        }
        final Map<String, Integer> containers = new LinkedHashMap<>();
        final View root = parent.getRootView();
        collectSurfaceContainers(root, 0, containers);
        Log.i(LOG_TAG, "window container (" + Integer.toHexString(System.identityHashCode(window))
                + "): qtWindow=" + parent.getClass().getName() + " chain=[" + chain + "] root="
                + (root != null ? root.getClass().getName() : "null") + " containers=" + containers);
    }

    private static void collectSurfaceContainers(final View view, final int depth, final Map<String, Integer> counts) {
        if (view == null || depth > 12)
            return;
        final String name = view.getClass().getName();
        if (name.contains("QtSurface") || name.contains("QtTextureView") || name.contains("TextureView")
                || name.contains("SurfaceView") || name.contains("QtWindow") || name.contains("QtLayout")) {
            Integer count = counts.get(name);
            counts.put(name, count == null ? 1 : count + 1);
        }
        if (view instanceof ViewGroup) {
            final ViewGroup group = (ViewGroup) view;
            final int count = group.getChildCount();
            for (int i = 0; i < count; i++)
                collectSurfaceContainers(group.getChildAt(i), depth + 1, counts);
        }
    }

    private static void retainFrameMetrics(final Window window) {
        synchronized (frameMetricSessions) {
            FrameMetricsSession session = frameMetricSessions.get(window);
            if (session == null) {
                session = new FrameMetricsSession(window);
                if (!session.start())
                    return;
                frameMetricSessions.put(window, session);
            }
            session.refs++;
        }
    }

    private static void releaseFrameMetrics(final Window window) {
        FrameMetricsSession toStop = null;
        synchronized (frameMetricSessions) {
            FrameMetricsSession session = frameMetricSessions.get(window);
            if (session == null)
                return;
            if (--session.refs <= 0) {
                frameMetricSessions.remove(window);
                toStop = session;
            }
        }
        if (toStop != null)
            toStop.stop();
    }

    private static final class MetricStats {
        long count;
        long sum;
        long min = Long.MAX_VALUE;
        long max;

        void add(final long value) {
            if (value < 0)
                return;
            if (count == 0) {
                min = value;
                max = value;
            } else {
                if (value < min)
                    min = value;
                if (value > max)
                    max = value;
            }
            count++;
            sum += value;
        }

        boolean has() {
            return count > 0;
        }

        void reset() {
            count = 0;
            sum = 0;
            min = Long.MAX_VALUE;
            max = 0;
        }
    }

    private static final class FrameMetricsAccumulator {
        private final String label;
        private long frames;
        private long drops;
        private long totalOver8;
        private long totalOver16;
        private long skewOver8;
        private long skewOver16;
        private long windowStartNs;
        private final MetricStats total = new MetricStats();
        private final MetricStats draw = new MetricStats();
        private final MetricStats sync = new MetricStats();
        private final MetricStats commandIssue = new MetricStats();
        private final MetricStats swapBuffers = new MetricStats();
        private final MetricStats gpu = new MetricStats();
        private final MetricStats vsyncSkew = new MetricStats();

        FrameMetricsAccumulator(final String label) {
            this.label = label;
        }

        private static long safeMetric(final FrameMetrics metrics, final int id) {
            try {
                return metrics.getMetric(id);
            } catch (Throwable ignored) {
                return -1;
            }
        }

        synchronized String add(final FrameMetrics metrics, final int dropCount, final long nowNs) {
            frames++;
            if (dropCount > 0)
                drops += dropCount;

            final long totalNs = safeMetric(metrics, FrameMetrics.TOTAL_DURATION);
            final long drawNs = safeMetric(metrics, FrameMetrics.DRAW_DURATION);
            final long syncNs = safeMetric(metrics, FrameMetrics.SYNC_DURATION);
            final long commandNs = safeMetric(metrics, FrameMetrics.COMMAND_ISSUE_DURATION);
            final long swapNs = safeMetric(metrics, FrameMetrics.SWAP_BUFFERS_DURATION);
            final long gpuNs = Build.VERSION.SDK_INT >= Build.VERSION_CODES.S
                    ? safeMetric(metrics, FrameMetrics.GPU_DURATION) : -1;
            final long intendedVsync = safeMetric(metrics, FrameMetrics.INTENDED_VSYNC_TIMESTAMP);
            final long vsync = safeMetric(metrics, FrameMetrics.VSYNC_TIMESTAMP);
            final long skewNs = (intendedVsync >= 0 && vsync >= intendedVsync) ? vsync - intendedVsync : -1;

            total.add(totalNs);
            draw.add(drawNs);
            sync.add(syncNs);
            commandIssue.add(commandNs);
            swapBuffers.add(swapNs);
            gpu.add(gpuNs);
            vsyncSkew.add(skewNs);

            if (totalNs > FRAME_SLOW_8_33MS_NS)
                totalOver8++;
            if (totalNs > FRAME_SLOW_16_67MS_NS)
                totalOver16++;
            if (skewNs > FRAME_SLOW_8_33MS_NS)
                skewOver8++;
            if (skewNs > FRAME_SLOW_16_67MS_NS)
                skewOver16++;

            if (windowStartNs == 0)
                windowStartNs = nowNs;
            if (nowNs > windowStartNs && nowNs - windowStartNs >= STATS_WINDOW_NS)
                return buildSummary(nowNs, "window", true);
            return null;
        }

        synchronized String flush(final String reason) {
            if (frames == 0)
                return null;
            return buildSummary(System.nanoTime(), reason, true);
        }

        private static void appendMetric(final StringBuilder sb, final String name, final MetricStats stats) {
            sb.append(' ').append(name);
            if (!stats.has()) {
                sb.append("[n/a]");
                return;
            }
            sb.append("[min=").append(fmtMs(stats.min / 1e6))
                    .append(" avg=").append(fmtMs((stats.sum / (double) stats.count) / 1e6))
                    .append(" max=").append(fmtMs(stats.max / 1e6)).append(']');
        }

        private String buildSummary(final long nowNs, final String reason, final boolean reset) {
            final long elapsedMs = nowNs > windowStartNs ? (nowNs - windowStartNs) / 1_000_000L : 0;
            final StringBuilder sb = new StringBuilder(256);
            sb.append("FrameMetrics (").append(label).append(", ").append(reason).append(", win=")
                    .append(elapsedMs).append("ms): hwui_frames=").append(frames)
                    .append(" drops=").append(drops);
            appendMetric(sb, "total_ms", total);
            appendMetric(sb, "draw_ms", draw);
            appendMetric(sb, "sync_ms", sync);
            appendMetric(sb, "cmd_issue_ms", commandIssue);
            appendMetric(sb, "swap_ms", swapBuffers);
            appendMetric(sb, "gpu_ms", gpu);
            appendMetric(sb, "vsync_skew_ms", vsyncSkew);
            sb.append(" total>8.33ms=").append(totalOver8)
                    .append(" total>16.67ms=").append(totalOver16)
                    .append(" skew>8.33ms=").append(skewOver8)
                    .append(" skew>16.67ms=").append(skewOver16);
            if (reset) {
                windowStartNs = nowNs;
                frames = 0;
                drops = 0;
                totalOver8 = 0;
                totalOver16 = 0;
                skewOver8 = 0;
                skewOver16 = 0;
                total.reset();
                draw.reset();
                sync.reset();
                commandIssue.reset();
                swapBuffers.reset();
                gpu.reset();
                vsyncSkew.reset();
            }
            return sb.toString();
        }
    }

    private static final class FrameMetricsSession implements Window.OnFrameMetricsAvailableListener {
        final Window window;
        final String label;
        final FrameMetricsAccumulator accumulator;
        HandlerThread thread;
        Handler handler;
        int refs;
        volatile boolean stopped;

        FrameMetricsSession(final Window window) {
            this.window = window;
            this.label = "win#" + Integer.toHexString(System.identityHashCode(window));
            this.accumulator = new FrameMetricsAccumulator(label);
        }

        boolean start() {
            try {
                thread = new HandlerThread("ObsFrameMetrics");
                thread.start();
                handler = new Handler(thread.getLooper());
                window.addOnFrameMetricsAvailableListener(this, handler);
                Log.i(LOG_TAG, "FrameMetrics diagnostics attached (" + label + ")");
                return true;
            } catch (Throwable t) {
                Log.w(LOG_TAG, "FrameMetrics diagnostics attach failed (" + label + "): " + t);
                cleanupThread();
                return false;
            }
        }

        void stop() {
            stopped = true;
            try {
                window.removeOnFrameMetricsAvailableListener(this);
            } catch (Throwable ignored) {
            }
            final String summary = accumulator.flush("detach");
            if (summary != null)
                Log.i(LOG_TAG, summary);
            cleanupThread();
        }

        void cleanupThread() {
            if (handler != null) {
                try {
                    handler.removeCallbacksAndMessages(null);
                } catch (Throwable ignored) {
                }
                handler = null;
            }
            if (thread != null) {
                try {
                    thread.quitSafely();
                } catch (Throwable ignored) {
                }
                thread = null;
            }
        }

        @Override
        public void onFrameMetricsAvailable(final Window window, final FrameMetrics metrics,
                final int dropCountSinceLastInvocation) {
            if (stopped)
                return;
            final String summary = accumulator.add(metrics, dropCountSinceLastInvocation, System.nanoTime());
            if (summary != null)
                Log.i(LOG_TAG, summary);
        }
    }

    @SuppressWarnings("deprecation")
    private static Display getActivityDisplay(final Activity activity) {
        if (activity == null)
            return null;
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            Display display = activity.getDisplay();
            if (display != null)
                return display;
        }
        WindowManager wm = activity.getWindowManager();
        return wm != null ? wm.getDefaultDisplay() : null;
    }

    /** Returns sorted unique refresh rates (in Hz) supported at the display's current physical resolution. */
    public static int[] getSupportedRefreshRates(final Activity activity) {
        Display display = getActivityDisplay(activity);
        if (display == null)
            return new int[0];

        Display.Mode current = display.getMode();
        Display.Mode[] modes = display.getSupportedModes();
        TreeSet<Integer> rates = new TreeSet<>();
        if (current != null && modes != null) {
            final int curW = current.getPhysicalWidth();
            final int curH = current.getPhysicalHeight();
            for (Display.Mode mode : modes) {
                if (mode == null)
                    continue;
                if (mode.getPhysicalWidth() == curW && mode.getPhysicalHeight() == curH) {
                    int hz = Math.round(mode.getRefreshRate());
                    if (hz > 0)
                        rates.add(hz);
                }
            }
        }
        if (rates.isEmpty()) {
            int fallback = Math.round(display.getRefreshRate());
            if (fallback > 0)
                rates.add(fallback);
        }

        int[] result = new int[rates.size()];
        int i = 0;
        for (Integer hz : rates)
            result[i++] = hz;
        return result;
    }

    private static boolean isVideoSurfaceView(final View view) {
        if (!(view instanceof SurfaceView))
            return false;
        synchronized (videoSurfaceViews) {
            return videoSurfaceViews.contains(view);
        }
    }

    /**
     * Requests a UI refresh rate on the Activity window and Qt UI surfaces without overriding
     * OBS video preview SurfaceViews:
     *   targetHz == 0  -> Auto (system default / dynamic refresh rate)
     *   targetHz < 0   -> Highest refresh rate supported at the current physical resolution
     *   targetHz > 0   -> Explicit target refresh rate (e.g. 60, 90, 120, 144, 165)
     */
    public static void setPreferredRefreshRate(final Activity activity, final int targetHz) {
        if (activity == null)
            return;
        Runnable apply = () -> applyPreferredRefreshRateOnUiThread(activity, targetHz);
        if (Looper.myLooper() == Looper.getMainLooper())
            apply.run();
        else
            ui.post(apply);
    }

    private static void applyPreferredRefreshRateOnUiThread(final Activity activity, final int targetHz) {
        if (activity.isFinishing() || activity.isDestroyed())
            return;
        Window window = activity.getWindow();
        if (window == null)
            return;

        final boolean isAuto = (targetHz == 0);
        int matchedModeId = 0;
        float matchedRate = 0.0f;
        if (!isAuto) {
            Display display = getActivityDisplay(activity);
            if (display != null) {
                Display.Mode current = display.getMode();
                Display.Mode[] modes = display.getSupportedModes();
                Display.Mode bestMode = null;
                float bestDiff = Float.MAX_VALUE;
                float highestRate = 0.0f;
                if (current != null && modes != null) {
                    final int curW = current.getPhysicalWidth();
                    final int curH = current.getPhysicalHeight();
                    for (Display.Mode mode : modes) {
                        if (mode == null)
                            continue;
                        if (mode.getPhysicalWidth() != curW || mode.getPhysicalHeight() != curH)
                            continue;
                        final float modeRate = mode.getRefreshRate();
                        if (targetHz < 0) {
                            if (modeRate > highestRate) {
                                highestRate = modeRate;
                                bestMode = mode;
                            }
                        } else {
                            float diff = Math.abs(modeRate - targetHz);
                            if (diff < bestDiff) {
                                bestDiff = diff;
                                bestMode = mode;
                            }
                        }
                    }
                }
                if (targetHz < 0) {
                    if (bestMode != null) {
                        matchedModeId = bestMode.getModeId();
                        matchedRate = bestMode.getRefreshRate();
                    } else {
                        matchedRate = display.getRefreshRate();
                    }
                } else if (bestMode != null && bestDiff <= 2.0f) {
                    matchedModeId = bestMode.getModeId();
                    matchedRate = bestMode.getRefreshRate();
                } else {
                    matchedRate = (float) targetHz;
                }
            } else if (targetHz > 0) {
                matchedRate = (float) targetHz;
            }
        }

        WindowManager.LayoutParams lp = window.getAttributes();
        if (lp != null) {
            boolean changed = lp.preferredDisplayModeId != matchedModeId
                    || Math.abs(lp.preferredRefreshRate - matchedRate) > 0.01f;
            lp.preferredDisplayModeId = matchedModeId;
            lp.preferredRefreshRate = matchedRate;
            if (changed) {
                window.setAttributes(lp);
            }
        }

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.VANILLA_ICE_CREAM) {
            window.setFrameRateBoostOnTouchEnabled(isAuto);
            window.setFrameRatePowerSavingsBalanced(isAuto);
            View decor = window.getDecorView();
            if (decor != null) {
                applyViewRequestedFrameRateRecursive(
                        decor, matchedRate > 0.0f ? matchedRate : View.REQUESTED_FRAME_RATE_CATEGORY_DEFAULT);
            }
        }

        final int[] surfaceCounts = new int[2]; // [0] = uiSurfaces, [1] = skippedVideoSurfaces
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            View decor = window.getDecorView();
            if (decor != null)
                applyUiSurfaceFrameRateRecursive(decor, matchedRate, surfaceCounts);
        }

        Log.i("OBS-display", "setPreferredRefreshRate: targetHz=" + targetHz
                + " modeId=" + matchedModeId + " rate=" + matchedRate
                + " uiSurfaces=" + surfaceCounts[0]
                + " skippedVideoSurfaces=" + surfaceCounts[1]);
    }

    private static void applyViewRequestedFrameRateRecursive(final View view, final float rate) {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.VANILLA_ICE_CREAM) {
            if (isVideoSurfaceView(view))
                return;
            view.setRequestedFrameRate(rate);
            if (view instanceof ViewGroup) {
                ViewGroup group = (ViewGroup) view;
                for (int i = 0; i < group.getChildCount(); i++) {
                    View child = group.getChildAt(i);
                    if (child != null)
                        applyViewRequestedFrameRateRecursive(child, rate);
                }
            }
        }
    }

    private static boolean applyUiSurfaceFrameRate(final Surface surface, final float rate) {
        if (surface == null || !surface.isValid())
            return false;
        try {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
                if (rate > 0.0f) {
                    surface.setFrameRate(rate,
                            Surface.FRAME_RATE_COMPATIBILITY_DEFAULT,
                            Surface.CHANGE_FRAME_RATE_ALWAYS);
                } else {
                    // Equivalent to Surface.clearFrameRate(): restores system dynamic selection.
                    surface.setFrameRate(0.0f,
                            Surface.FRAME_RATE_COMPATIBILITY_DEFAULT,
                            Surface.CHANGE_FRAME_RATE_ONLY_IF_SEAMLESS);
                }
            } else if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                surface.setFrameRate(rate > 0.0f ? rate : 0.0f, Surface.FRAME_RATE_COMPATIBILITY_DEFAULT);
            } else {
                return false;
            }
            return true;
        } catch (Throwable ignored) {
            return false;
        }
    }

    private static void applyUiSurfaceFrameRateRecursive(final View view, final float rate, final int[] counts) {
        if (view instanceof SurfaceView) {
            if (isVideoSurfaceView(view)) {
                counts[1]++;
                return;
            }
            SurfaceHolder holder = ((SurfaceView) view).getHolder();
            Surface surface = holder != null ? holder.getSurface() : null;
            if (surface != null && surface.isValid()) {
                if (applyUiSurfaceFrameRate(surface, rate))
                    counts[0]++;
            }
        }
        if (view instanceof ViewGroup) {
            ViewGroup group = (ViewGroup) view;
            for (int i = 0; i < group.getChildCount(); i++) {
                View child = group.getChildAt(i);
                if (child != null)
                    applyUiSurfaceFrameRateRecursive(child, rate, counts);
            }
        }
    }

    private static final class Retired {
        final int generation;
        final Surface surface;
        final SurfaceTexture texture;

        Retired(int generation, Surface surface, SurfaceTexture texture) {
            this.generation = generation;
            this.surface = surface;
            this.texture = texture;
        }

        void release() {
            surface.release();
            texture.release();
        }
    }

    private final long id;
    private final ViewGroup parent;
    private final int role;
    private final ArrayDeque<Retired> retired = new ArrayDeque<>();
    private View view;
    private SurfaceView surfaceView;
    private Surface surface;
    private boolean surfaceOwned;
    private int generation;
    private int releasedGeneration;
    private int surfaceViewMode;
    private String backendName = "TextureView";
    private String zOrderName = "n/a";
    private boolean resizeLocked;
    private boolean closed;

    private Window statsWindow;
    private long diagnosticsNextAttachNs;
    private long textureWindowStartNs;
    private long textureLastUpdateNs;
    private long textureUpdates;
    private long textureIntervalCount;
    private long textureIntervalSumNs;
    private long textureIntervalMinNs;
    private long textureIntervalMaxNs;
    private long textureGapGt12ms;
    private long textureGapGt20ms;

    private static native void nativeSurfaceChanged(long id, Surface surface, int generation);
    private static native String nativeGetSystemProperty(String key);
    private static native void nativeViewOrderResult(long requestId, boolean above);

    public ObsDisplayHost(ViewGroup parent, long id, int role) {
        this.parent = parent;
        this.id = id;
        this.role = role;
        ui.post(this::mount);
    }

    private void attachDiagnosticsOnUi() {
        if (closed || view == null || !view.isAttachedToWindow())
            return;
        if (!refreshDisplayStatsEnabled())
            return;
        final Activity activity = findActivity(view.getContext());
        final Window window = activity != null ? activity.getWindow() : null;
        if (window == null)
            return;
        if (statsWindow == window)
            return;
        detachDiagnosticsOnUi();
        retainFrameMetrics(window);
        statsWindow = window;
        logWindowContainerOnce(window, parent);
    }

    private void detachDiagnosticsOnUi() {
        if (statsWindow == null)
            return;
        flushTextureStats(System.nanoTime(), "detach");
        releaseFrameMetrics(statsWindow);
        statsWindow = null;
    }

    private static String roleName(final int role) {
        switch (role) {
            case ROLE_MAIN_EMBEDDED:
                return "main";
            case ROLE_FLOATING_WINDOW:
                return "floating";
            case ROLE_DIALOG_EMBEDDED:
                return "dialog";
            default:
                return "unknown";
        }
    }

    private void logBackendSelectionOnUi(final String event) {
        if (!refreshDisplayStatsEnabled())
            return;
        Log.i(LOG_TAG, "ObsDisplayHost#" + id + " " + event + ": backend=" + backendName
                + " role=" + roleName(role) + " zOrder=" + zOrderName
                + " mode=" + surfaceViewMode + " gen=" + generation);
    }

    // Mode 2 is the default 3-tier layout: behind-window SurfaceView for QMainWindow embedded
    // previews, mediaOverlay SurfaceView for floating windows, and TextureView for dialog-embedded
    // previews. Mode 1 (main-only SurfaceView) and Mode 0 (all TextureView) are rollbacks via
    // debug.obs.display.surface_view.
    private static int parseSurfaceViewMode(final String raw) {
        if (raw == null || raw.trim().isEmpty())
            return 2;
        final String value = raw.trim();
        if ("0".equals(value))
            return 0;
        if ("1".equals(value))
            return 1;
        return 2;
    }

    private void recordTextureUpdate() {
        final long now = System.nanoTime();
        if (textureWindowStartNs == 0)
            textureWindowStartNs = now;
        textureUpdates++;
        if (textureLastUpdateNs != 0) {
            final long interval = now - textureLastUpdateNs;
            if (interval > 0) {
                textureIntervalCount++;
                textureIntervalSumNs += interval;
                if (textureIntervalCount == 1 || interval < textureIntervalMinNs)
                    textureIntervalMinNs = interval;
                if (interval > textureIntervalMaxNs)
                    textureIntervalMaxNs = interval;
                if (interval > FRAME_GAP_12MS_NS)
                    textureGapGt12ms++;
                if (interval > FRAME_GAP_20MS_NS)
                    textureGapGt20ms++;
            }
        }
        textureLastUpdateNs = now;
        if (now > textureWindowStartNs && now - textureWindowStartNs >= STATS_WINDOW_NS)
            flushTextureStats(now, "window");
    }

    private void flushTextureStats(final long now, final String reason) {
        if (textureWindowStartNs == 0 || textureUpdates == 0)
            return;
        final long elapsedMs = now > textureWindowStartNs ? (now - textureWindowStartNs) / 1_000_000L : 0;
        final String dims = (view != null ? view.getWidth() + "x" + view.getHeight() : "0x0") + "#"
                + Integer.toHexString(view != null ? System.identityHashCode(view) : 0);
        final double minMs = textureIntervalCount > 0 ? textureIntervalMinNs / 1e6 : 0.0;
        final double avgMs = textureIntervalCount > 0
                ? (textureIntervalSumNs / (double) textureIntervalCount) / 1e6 : 0.0;
        final double maxMs = textureIntervalCount > 0 ? textureIntervalMaxNs / 1e6 : 0.0;
        Log.i(LOG_TAG, "TextureView stats (" + dims + ", " + reason + ", win=" + elapsedMs + "ms): updates="
                + textureUpdates + " intervals=" + textureIntervalCount + " interval_ms[min="
                + fmtMs(minMs) + " avg=" + fmtMs(avgMs) + " max=" + fmtMs(maxMs) + "] gaps>12ms="
                + textureGapGt12ms + " gaps>20ms=" + textureGapGt20ms);
        textureWindowStartNs = now;
        textureUpdates = 0;
        textureIntervalCount = 0;
        textureIntervalSumNs = 0;
        textureIntervalMinNs = 0;
        textureIntervalMaxNs = 0;
        textureGapGt12ms = 0;
        textureGapGt20ms = 0;
    }

    private synchronized void mount() {
        if (closed)
            return;

        surfaceViewMode = parseSurfaceViewMode(readSystemProperty("debug.obs.display.surface_view"));
        final boolean useSurfaceView =
                (role == ROLE_MAIN_EMBEDDED && surfaceViewMode >= 1)
                || (role == ROLE_FLOATING_WINDOW && surfaceViewMode >= 2);
        if (useSurfaceView)
            mountSurfaceView();
        else
            mountTextureView();
        logBackendSelectionOnUi("mount");
    }

    private void mountTextureView() {
        TextureView tv = new TextureView(parent.getContext());
        tv.setFocusable(false);
        tv.setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_NO);
        tv.setSurfaceTextureListener(this);
        tv.addOnAttachStateChangeListener(new View.OnAttachStateChangeListener() {
            @Override
            public void onViewAttachedToWindow(View v) {
                synchronized (ObsDisplayHost.this) {
                    if (!closed)
                        attachDiagnosticsOnUi();
                }
            }

            @Override
            public void onViewDetachedFromWindow(View v) {
                synchronized (ObsDisplayHost.this) {
                    detachDiagnosticsOnUi();
                }
            }
        });
        backendName = "TextureView";
        zOrderName = "window";
        view = tv;
        addHostView(tv);
        attachDiagnosticsOnUi();
    }

    private void mountSurfaceView() {
        SurfaceView sv = new SurfaceView(parent.getContext());
        sv.setFocusable(false);
        sv.setClickable(false);
        sv.setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_NO);
        // Behind-window for main previews; floating windows use a media overlay so they layer
        // above the main window's behind-window SurfaceView.
        final boolean mediaOverlay = (role == ROLE_FLOATING_WINDOW);
        sv.setZOrderOnTop(false);
        sv.setZOrderMediaOverlay(mediaOverlay);
        backendName = "SurfaceView";
        zOrderName = mediaOverlay ? "mediaOverlay" : "behind";
        sv.getHolder().addCallback(this);
        sv.addOnAttachStateChangeListener(new View.OnAttachStateChangeListener() {
            @Override
            public void onViewAttachedToWindow(View v) {
                synchronized (ObsDisplayHost.this) {
                    if (!closed)
                        attachDiagnosticsOnUi();
                }
            }

            @Override
            public void onViewDetachedFromWindow(View v) {
                synchronized (ObsDisplayHost.this) {
                    detachDiagnosticsOnUi();
                }
            }
        });
        surfaceView = sv;
        synchronized (videoSurfaceViews) {
            videoSurfaceViews.add(sv);
        }
        view = sv;
        addHostView(sv);
        attachSurfaceViewSurface(sv.getHolder());
        attachDiagnosticsOnUi();
    }

    private void addHostView(final View hostView) {
        // Use QtLayout's own LayoutParams type. This preview fills its QtWindow,
        // which already follows Qt's geometry, insets and stacking order.
        parent.addView(hostView);
        ViewGroup.LayoutParams params = hostView.getLayoutParams();
        params.width = ViewGroup.LayoutParams.MATCH_PARENT;
        params.height = ViewGroup.LayoutParams.MATCH_PARENT;
        hostView.setLayoutParams(params);
    }

    @Override
    public synchronized void onSurfaceTextureAvailable(SurfaceTexture texture, int width, int height) {
        if (closed)
            return;
        surface = new Surface(texture);
        surfaceOwned = true;
        final int gen = ++generation;
        nativeSurfaceChanged(id, surface, gen);
        logBackendSelectionOnUi("attach");
        attachDiagnosticsOnUi();
    }

    @Override
    public void onSurfaceTextureSizeChanged(SurfaceTexture texture, int width, int height) {}

    @Override
    public synchronized boolean onSurfaceTextureDestroyed(SurfaceTexture texture) {
        detachDiagnosticsOnUi();
        textureLastUpdateNs = 0;
        if (surface == null)
            return true;

        Surface old = surface;
        surface = null;
        surfaceOwned = false;
        if (closed) {
            old.release();
            return true;
        }

        retired.add(new Retired(++generation, old, texture));
        nativeSurfaceChanged(id, null, generation);
        // Keep the buffer queue connected until OBS destroys its EGL swapchain.
        return false;
    }

    private synchronized void attachSurfaceViewSurface(final SurfaceHolder holder) {
        if (closed || holder == null)
            return;
        final Surface next = holder.getSurface();
        if (next == null || !next.isValid())
            return;
        if (surface == next)
            return; // Pure layout resize: Qt/OBSQTDisplay handles obs_display_resize().
        // Borrowed from SurfaceHolder; Android owns this Surface and we must never release() it.
        surface = next;
        surfaceOwned = false;
        final int gen = ++generation;
        nativeSurfaceChanged(id, next, gen);
        logBackendSelectionOnUi("attach");
        attachDiagnosticsOnUi();
    }

    @Override
    public void surfaceCreated(SurfaceHolder holder) {
        attachSurfaceViewSurface(holder);
    }

    @Override
    public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
        attachSurfaceViewSurface(holder);
    }

    @Override
    public synchronized void surfaceDestroyed(SurfaceHolder holder) {
        detachDiagnosticsOnUi();
        textureLastUpdateNs = 0;
        resizeLocked = false;
        final Surface old = surface;
        surface = null;
        surfaceOwned = false;
        if (old == null)
            return;
        if (closed)
            return;

        // Never call release() on the SurfaceHolder's Surface: Android owns it.
        // Notify native to destroy/detach the EGLSurface, then wait (bounded)
        // until OBS has detached it before returning to the framework.
        final int gen = ++generation;
        nativeSurfaceChanged(id, null, gen);
        final long deadline = System.nanoTime() + SURFACE_DESTROY_WAIT_NS;
        boolean detached = releasedGeneration >= gen;
        while (!detached && !closed) {
            final long remaining = deadline - System.nanoTime();
            if (remaining <= 0)
                break;
            try {
                wait(remaining / 1_000_000L, (int) (remaining % 1_000_000L));
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
                break;
            }
            detached = releasedGeneration >= gen;
        }
        if (!detached && !closed) {
            Log.w(LOG_TAG, "surfaceDestroyed timed out waiting for EGL detach (id=" + id
                    + " gen=" + gen + " backend=" + backendName + " role=" + roleName(role) + ")");
        }
    }

    @Override
    public synchronized void onSurfaceTextureUpdated(SurfaceTexture texture) {
        if (closed)
            return;
        if (!refreshDisplayStatsEnabled()) {
            if (statsWindow != null)
                detachDiagnosticsOnUi();
            return;
        }
        if (view != null && view.isAttachedToWindow() && statsWindow == null) {
            final long now = System.nanoTime();
            if (now >= diagnosticsNextAttachNs) {
                diagnosticsNextAttachNs = now + STATS_ATTACH_RETRY_NS;
                attachDiagnosticsOnUi();
            }
        }
        recordTextureUpdate();
    }

    public synchronized void releaseRetired(int throughGeneration) {
        while (!retired.isEmpty() && retired.peek().generation <= throughGeneration)
            retired.remove().release();
        if (throughGeneration > releasedGeneration)
            releasedGeneration = throughGeneration;
        notifyAll();
    }

    /**
     * Locks SurfaceView's buffer size during interactive window resize drags so SurfaceFlinger
     * scales the live buffer in hardware (SCALING_MODE_SCALE_TO_WINDOW) at display refresh rate
     * instead of rejecting mismatched frames under BLASTBufferQueue's SCALING_MODE_FREEZE.
     * Unlocking calls setSizeFromLayout() to restore 1:1 native pixel resolution.
     */
    public void setResizeLock(final boolean locked) {
        ui.post(() -> {
            synchronized (ObsDisplayHost.this) {
                if (closed || surfaceView == null)
                    return;
                final SurfaceHolder holder = surfaceView.getHolder();
                if (holder == null)
                    return;
                if (locked) {
                    if (!resizeLocked && !"0".equals(readSystemProperty("debug.obs.display.vsync_presenter"))) {
                        final int fw = surfaceView.getWidth();
                        final int fh = surfaceView.getHeight();
                        if (fw > 0 && fh > 0) {
                            resizeLocked = true;
                            holder.setFixedSize(fw, fh);
                        }
                    }
                } else if (resizeLocked) {
                    resizeLocked = false;
                    holder.setSizeFromLayout();
                }
            }
        });
    }

    public synchronized void close() {
        closed = true;
        resizeLocked = false;
        if (surfaceOwned && surface != null)
            surface.release();
        surface = null;
        surfaceOwned = false;
        releaseRetired(Integer.MAX_VALUE);
        ui.post(() -> {
            synchronized (ObsDisplayHost.this) {
                detachDiagnosticsOnUi();
                final View hostView = view;
                if (hostView != null) {
                    if (surfaceView != null && hostView == surfaceView) {
                        synchronized (videoSurfaceViews) {
                            videoSurfaceViews.remove(surfaceView);
                        }
                        final SurfaceHolder holder = surfaceView.getHolder();
                        if (holder != null)
                            holder.removeCallback(ObsDisplayHost.this);
                    }
                    parent.removeView(hostView);
                }
                view = null;
                surfaceView = null;
            }
        });
    }
}
