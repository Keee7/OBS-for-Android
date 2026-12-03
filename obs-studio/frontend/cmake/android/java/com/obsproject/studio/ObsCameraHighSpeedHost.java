/* SPDX-License-Identifier: GPL-2.0-or-later */
package com.obsproject.studio;

import android.annotation.SuppressLint;
import android.content.Context;
import android.hardware.camera2.CameraCaptureSession;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraConstrainedHighSpeedCaptureSession;
import android.hardware.camera2.CameraDevice;
import android.hardware.camera2.CameraManager;
import android.hardware.camera2.CaptureRequest;
import android.hardware.camera2.params.OutputConfiguration;
import android.hardware.camera2.params.SessionConfiguration;
import android.hardware.camera2.params.StreamConfigurationMap;
import android.os.Build;
import android.os.Handler;
import android.os.HandlerThread;
import android.util.Log;
import android.util.Range;
import android.util.Size;
import android.view.Surface;

import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.Executor;
import java.util.concurrent.atomic.AtomicLong;

/**
 * Lightweight, non-blocking, per-session Camera2 Constrained High-Speed bridge.
 *
 * Each start() allocates an independent session ID so multiple Camera2 sources
 * never close each other. openCamera() and createCaptureSession() run
 * asynchronously on a dedicated HandlerThread so OBS's video thread is never
 * blocked; if stop(id, ...) is called while open/configure is still in flight,
 * late onOpened()/onConfigured() callbacks immediately close the late
 * CameraDevice/CameraCaptureSession without leaking hardware handles.
 */
public final class ObsCameraHighSpeedHost {
    private static final String TAG = "ObsCamHS";

    private static final Object THREAD_LOCK = new Object();
    private static HandlerThread sThread;
    private static Handler sHandler;

    private static final AtomicLong NEXT_ID = new AtomicLong(0);
    private static final ConcurrentHashMap<Long, SessionState> SESSIONS = new ConcurrentHashMap<>();

    private static final class SessionState {
        final long id;
        final String cameraId;
        final int fpsLo;
        final int fpsHi;
        final Object lock = new Object();

        Surface surface;
        CameraDevice device;
        CameraConstrainedHighSpeedCaptureSession session;
        float zoomRatio = 1.0f;
        volatile boolean closed = false;
        volatile boolean failed = false;
        volatile String error = "";

        SessionState(long id, String cameraId, Surface surface, int fpsLo, int fpsHi) {
            this.id = id;
            this.cameraId = cameraId;
            this.surface = surface;
            this.fpsLo = fpsLo;
            this.fpsHi = fpsHi;
        }
    }

    private ObsCameraHighSpeedHost() {}

    private static native void nativeOnSessionFailed(long sessionId);

    // Publish while holding st.lock so stop() can discard the native entry
    // after every in-flight notification for this session is complete.
    private static void markFailedLocked(SessionState st, String message) {
        if (st.closed || st.failed) return;
        st.error = message != null ? message : "unknown error";
        st.failed = true;
        try {
            nativeOnSessionFailed(st.id);
        } catch (UnsatisfiedLinkError ignored) {
            // Older native hosts read isFailed() directly.
        }
    }

    private static Handler ensureHandler() {
        synchronized (THREAD_LOCK) {
            if (sThread == null || !sThread.isAlive()) {
                sThread = new HandlerThread("ObsCamHS");
                sThread.setDaemon(true);
                sThread.start();
                sHandler = new Handler(sThread.getLooper());
            }
            return sHandler;
        }
    }

    public static String lastError(long sessionId) {
        final SessionState st = SESSIONS.get(sessionId);
        return (st != null && st.error != null) ? st.error : "";
    }

    public static boolean isFailed(long sessionId) {
        if (sessionId <= 0) {
            return true;
        }
        final SessionState st = SESSIONS.get(sessionId);
        return st == null || st.failed;
    }

    /**
     * Queries supported Constrained High-Speed Video (w, h, fpsLo, fpsHi) tuples via the
     * official Camera2 StreamConfigurationMap API. Returns a flat int array [w, h, lo, hi, ...].
     */
    public static int[] getHighSpeedConfigs(Context ctx, String cameraId) {
        if (ctx == null || cameraId == null || cameraId.isEmpty()) {
            return new int[0];
        }
        try {
            final CameraManager manager = (CameraManager) ctx.getSystemService(Context.CAMERA_SERVICE);
            if (manager == null) {
                return new int[0];
            }
            final CameraCharacteristics chars = manager.getCameraCharacteristics(cameraId);
            final StreamConfigurationMap map = chars.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP);
            if (map == null) {
                return new int[0];
            }
            final Size[] sizes = map.getHighSpeedVideoSizes();
            if (sizes == null || sizes.length == 0) {
                return new int[0];
            }
            final List<Integer> out = new ArrayList<>();
            for (Size sz : sizes) {
                if (sz == null || sz.getWidth() <= 0 || sz.getHeight() <= 0) {
                    continue;
                }
                final Range<Integer>[] ranges = map.getHighSpeedVideoFpsRangesFor(sz);
                if (ranges == null) {
                    continue;
                }
                for (Range<Integer> r : ranges) {
                    if (r == null) {
                        continue;
                    }
                    final int lo = r.getLower();
                    final int hi = r.getUpper();
                    if (lo > 0 && hi >= 60 && lo <= hi) {
                        out.add(sz.getWidth());
                        out.add(sz.getHeight());
                        out.add(lo);
                        out.add(hi);
                    }
                }
            }
            final int[] arr = new int[out.size()];
            for (int i = 0; i < out.size(); i++) {
                arr[i] = out.get(i);
            }
            return arr;
        } catch (Throwable t) {
            Log.w(TAG, "getHighSpeedConfigs(" + cameraId + ") failed: " + t.getMessage());
            return new int[0];
        }
    }

    /**
     * Starts an asynchronous high-speed capture session for one source.
     * Returns a positive session ID immediately without blocking the caller, or 0 on invalid arguments.
     * Ownership of {@code surface} is taken only when returning a non-zero ID.
     */
    @SuppressLint("MissingPermission")
    public static long start(Context ctx, String cameraId, Surface surface, int fpsLo, int fpsHi) {
        if (ctx == null || cameraId == null || cameraId.isEmpty() || surface == null || !surface.isValid()) {
            Log.w(TAG, "start rejected: invalid arguments (ctx/cameraId/surface)");
            return 0L;
        }
        if (fpsLo <= 0 || fpsHi < fpsLo) {
            Log.w(TAG, "start rejected: invalid fps range " + fpsLo + "-" + fpsHi);
            return 0L;
        }

        final CameraManager manager = (CameraManager) ctx.getSystemService(Context.CAMERA_SERVICE);
        if (manager == null) {
            Log.w(TAG, "start rejected: CameraManager unavailable");
            return 0L;
        }

        final Handler handler = ensureHandler();
        final long id = NEXT_ID.incrementAndGet();
        final SessionState st = new SessionState(id, cameraId, surface, fpsLo, fpsHi);
        SESSIONS.put(id, st);

        if (!handler.post(() -> openAsync(manager, st, handler))) {
            SESSIONS.remove(id);
            return 0L;
        }
        return id;
    }

    @SuppressLint("MissingPermission")
    private static void openAsync(CameraManager manager, SessionState st, Handler handler) {
        synchronized (st.lock) {
            if (st.closed) {
                return;
            }
        }
        try {
            manager.openCamera(st.cameraId, new CameraDevice.StateCallback() {
                @Override
                public void onOpened(CameraDevice camera) {
                    Surface targetSurface;
                    synchronized (st.lock) {
                        if (st.closed) {
                            safeCloseDevice(camera);
                            return;
                        }
                        st.device = camera;
                        targetSurface = st.surface;
                    }
                    if (targetSurface == null || !targetSurface.isValid()) {
                        failSession(st, "surface invalidated before configure");
                        return;
                    }
                    configureSessionAsync(st, camera, targetSurface, handler);
                }

                @Override
                public void onDisconnected(CameraDevice camera) {
                    Log.w(TAG, "session#" + st.id + " camera disconnected: " + st.cameraId);
                    synchronized (st.lock) {
                        if (st.device == camera) {
                            st.device = null;
                        }
                        markFailedLocked(st, "camera disconnected");
                    }
                    safeCloseDevice(camera);
                }

                @Override
                public void onError(CameraDevice camera, int error) {
                    Log.w(TAG, "session#" + st.id + " camera error=" + error + " id=" + st.cameraId);
                    synchronized (st.lock) {
                        if (st.device == camera) {
                            st.device = null;
                        }
                        markFailedLocked(st, "camera error=" + error);
                    }
                    safeCloseDevice(camera);
                }
            }, handler);
        } catch (Throwable t) {
            failSession(st, "openCamera threw: " + t.getMessage());
        }
    }

    private static void configureSessionAsync(SessionState st, CameraDevice device, Surface surface, Handler handler) {
        final Executor executor = handler::post;
        try {
            final OutputConfiguration outCfg = new OutputConfiguration(surface);
            final SessionConfiguration sessCfg = new SessionConfiguration(
                    SessionConfiguration.SESSION_HIGH_SPEED,
                    Collections.singletonList(outCfg),
                    executor,
                    new CameraCaptureSession.StateCallback() {
                        @Override
                        public void onConfigured(CameraCaptureSession session) {
                            CameraConstrainedHighSpeedCaptureSession hsSession;
                            CameraDevice dev;
                            Surface surf;
                            synchronized (st.lock) {
                                if (st.closed || st.device != device) {
                                    safeCloseSession(session);
                                    return;
                                }
                                if (!(session instanceof CameraConstrainedHighSpeedCaptureSession)) {
                                    safeCloseSession(session);
                                    failSessionLocked(st, "session is not CameraConstrainedHighSpeedCaptureSession");
                                    return;
                                }
                                hsSession = (CameraConstrainedHighSpeedCaptureSession) session;
                                st.session = hsSession;
                                dev = st.device;
                                surf = st.surface;
                            }
                            if (dev == null || surf == null || !surf.isValid()) {
                                failSession(st, "device/surface gone before burst");
                                return;
                            }
                            try {
                                submitRepeatingBurst(st, hsSession, dev, surf, handler);
                                Log.i(TAG, "session#" + st.id + " high-speed capture started: camera=" + st.cameraId
                                        + " fps=" + st.fpsLo + "-" + st.fpsHi);
                            } catch (Throwable t) {
                                failSession(st, "setRepeatingBurst(" + st.fpsLo + "-" + st.fpsHi + ") threw: "
                                        + t.getMessage());
                            }
                        }

                        @Override
                        public void onConfigureFailed(CameraCaptureSession session) {
                            safeCloseSession(session);
                            failSession(st, "high-speed session configure failed");
                        }
                    });
            device.createCaptureSession(sessCfg);
        } catch (Throwable t) {
            failSession(st, "createCaptureSession(HIGH_SPEED) threw: " + t.getMessage());
        }
    }

    private static void failSession(SessionState st, String msg) {
        CameraConstrainedHighSpeedCaptureSession sess;
        CameraDevice dev;
        synchronized (st.lock) {
            if (st.closed) {
                return;
            }
            markFailedLocked(st, msg);
            sess = st.session;
            dev = st.device;
            st.session = null;
            st.device = null;
        }
        Log.w(TAG, "session#" + st.id + " failed (" + st.cameraId + " " + st.fpsLo + "-" + st.fpsHi + "): " + msg);
        if (sess != null) {
            safeCloseSession(sess);
        }
        if (dev != null) {
            safeCloseDevice(dev);
        }
    }

    private static void failSessionLocked(SessionState st, String msg) {
        markFailedLocked(st, msg);
        final CameraConstrainedHighSpeedCaptureSession sess = st.session;
        final CameraDevice dev = st.device;
        st.session = null;
        st.device = null;
        Log.w(TAG, "session#" + st.id + " failed (" + st.cameraId + " " + st.fpsLo + "-" + st.fpsHi + "): " + msg);
        if (sess != null) {
            safeCloseSession(sess);
        }
        if (dev != null) {
            safeCloseDevice(dev);
        }
    }

    private static void submitRepeatingBurst(SessionState st, CameraConstrainedHighSpeedCaptureSession hsSession,
            CameraDevice dev, Surface surf, Handler handler) throws Exception {
        final float zoom;
        synchronized (st.lock) {
            if (st.closed || st.session != hsSession) {
                return;
            }
            zoom = st.zoomRatio;
        }
        final CaptureRequest.Builder builder = dev.createCaptureRequest(CameraDevice.TEMPLATE_RECORD);
        builder.addTarget(surf);
        builder.set(CaptureRequest.CONTROL_MODE, CaptureRequest.CONTROL_MODE_AUTO);
        builder.set(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, new Range<>(st.fpsLo, st.fpsHi));
        if (Build.VERSION.SDK_INT >= 30 && zoom > 0.0f) {
            builder.set(CaptureRequest.CONTROL_ZOOM_RATIO, zoom);
        }
        final List<CaptureRequest> burst = hsSession.createHighSpeedRequestList(builder.build());
        synchronized (st.lock) {
            if (st.closed || st.session != hsSession) {
                return;
            }
        }
        hsSession.setRepeatingBurst(burst, null, handler);
    }

    /**
     * Updates CONTROL_ZOOM_RATIO live on a running high-speed session without restarting capture.
     */
    public static void setZoomRatio(long sessionId, float zoomRatio) {
        if (sessionId <= 0 || zoomRatio <= 0.0f) {
            return;
        }
        final SessionState st = SESSIONS.get(sessionId);
        if (st == null) {
            return;
        }
        final CameraConstrainedHighSpeedCaptureSession hsSession;
        final CameraDevice dev;
        final Surface surf;
        synchronized (st.lock) {
            if (st.closed) {
                return;
            }
            st.zoomRatio = zoomRatio;
            hsSession = st.session;
            dev = st.device;
            surf = st.surface;
        }
        if (hsSession != null && dev != null && surf != null && surf.isValid()) {
            final Handler handler = ensureHandler();
            handler.post(() -> {
                try {
                    submitRepeatingBurst(st, hsSession, dev, surf, handler);
                } catch (Throwable t) {
                    Log.w(TAG, "session#" + st.id + " setZoomRatio(" + zoomRatio + ") failed: " + t.getMessage());
                }
            });
        }
    }

    /**
     * Stops only the session identified by {@code sessionId}.
     * Never affects other active high-speed sessions.
     */
    public static void stop(long sessionId, String reason) {
        if (sessionId <= 0) {
            return;
        }
        final SessionState st = SESSIONS.remove(sessionId);
        if (st == null) {
            return;
        }

        final CameraConstrainedHighSpeedCaptureSession sess;
        final CameraDevice dev;
        final Surface surf;
        synchronized (st.lock) {
            st.closed = true;
            sess = st.session;
            dev = st.device;
            surf = st.surface;
            st.session = null;
            st.device = null;
            st.surface = null;
        }

        if (sess != null) {
            try {
                sess.stopRepeating();
            } catch (Throwable ignored) {
            }
            safeCloseSession(sess);
        }
        if (dev != null) {
            safeCloseDevice(dev);
        }
        if (surf != null) {
            try {
                surf.release();
            } catch (Throwable ignored) {
            }
        }
        Log.i(TAG, "session#" + sessionId + " high-speed capture stopped (" + (reason != null ? reason : "") + ")");
    }

    private static void safeCloseSession(CameraCaptureSession session) {
        try {
            session.close();
        } catch (Throwable ignored) {
        }
    }

    private static void safeCloseDevice(CameraDevice device) {
        try {
            device.close();
        } catch (Throwable ignored) {
        }
    }
}
