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
import android.os.Handler;
import android.os.HandlerThread;
import android.util.Log;
import android.util.Range;
import android.util.Size;
import android.view.Surface;

import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.Executor;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicReference;

/**
 * Lightweight Camera2 Constrained High-Speed Capture Session bridge.
 *
 * Android Camera2 NDK does not expose createConstrainedHighSpeedCaptureSession /
 * SESSION_HIGH_SPEED. The native android-camera plugin creates an AImageReader
 * (AIMAGE_FORMAT_PRIVATE + GPU_SAMPLED_IMAGE) and passes its ANativeWindow through
 * the libobs camera host bus; the frontend converts it via ANativeWindow_toSurface()
 * and hands it here so high-speed frames (60/120/240 fps) feed directly into the
 * existing zero-copy GPU passthrough pipeline.
 */
public final class ObsCameraHighSpeedHost {
    private static final String TAG = "ObsCamHS";
    private static final long TIMEOUT_MS = 5000L;

    private static final Object LOCK = new Object();
    private static HandlerThread sThread;
    private static Handler sHandler;
    private static CameraDevice sDevice;
    private static CameraConstrainedHighSpeedCaptureSession sSession;
    private static Surface sSurface;
    private static volatile String sLastError = "";

    private ObsCameraHighSpeedHost() {}

    private static Handler ensureHandler() {
        if (sThread == null || !sThread.isAlive()) {
            sThread = new HandlerThread("ObsCamHS");
            sThread.setDaemon(true);
            sThread.start();
            sHandler = new Handler(sThread.getLooper());
        }
        return sHandler;
    }

    public static String lastError() {
        return sLastError != null ? sLastError : "";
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

    @SuppressLint("MissingPermission")
    public static boolean start(Context ctx, String cameraId, Surface surface, int fpsLo, int fpsHi) {
        synchronized (LOCK) {
            stopLocked("restart");
            sLastError = "";

            if (ctx == null || cameraId == null || cameraId.isEmpty() || surface == null || !surface.isValid()) {
                sLastError = "invalid arguments (ctx/cameraId/surface)";
                Log.w(TAG, "start failed: " + sLastError);
                return false;
            }
            if (fpsLo <= 0 || fpsHi < fpsLo) {
                sLastError = "invalid fps range " + fpsLo + "-" + fpsHi;
                Log.w(TAG, "start failed: " + sLastError);
                return false;
            }

            final CameraManager manager = (CameraManager) ctx.getSystemService(Context.CAMERA_SERVICE);
            if (manager == null) {
                sLastError = "CameraManager unavailable";
                Log.w(TAG, "start failed: " + sLastError);
                return false;
            }

            final Handler handler = ensureHandler();
            final Executor executor = handler::post;

            final CountDownLatch openLatch = new CountDownLatch(1);
            final AtomicReference<CameraDevice> devRef = new AtomicReference<>();
            final AtomicReference<String> errRef = new AtomicReference<>();

            try {
                manager.openCamera(cameraId, new CameraDevice.StateCallback() {
                    @Override
                    public void onOpened(CameraDevice camera) {
                        devRef.set(camera);
                        openLatch.countDown();
                    }

                    @Override
                    public void onDisconnected(CameraDevice camera) {
                        Log.w(TAG, "camera disconnected: " + cameraId);
                        errRef.compareAndSet(null, "camera disconnected");
                        try {
                            camera.close();
                        } catch (Throwable ignored) {
                        }
                        openLatch.countDown();
                    }

                    @Override
                    public void onError(CameraDevice camera, int error) {
                        Log.w(TAG, "camera error=" + error + " id=" + cameraId);
                        errRef.compareAndSet(null, "camera error=" + error);
                        try {
                            camera.close();
                        } catch (Throwable ignored) {
                        }
                        openLatch.countDown();
                    }
                }, handler);
            } catch (Throwable t) {
                sLastError = "openCamera threw: " + t.getMessage();
                Log.e(TAG, sLastError, t);
                return false;
            }

            try {
                if (!openLatch.await(TIMEOUT_MS, TimeUnit.MILLISECONDS)) {
                    sLastError = "openCamera timed out";
                    Log.w(TAG, sLastError);
                    return false;
                }
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
                sLastError = "openCamera interrupted";
                return false;
            }

            final CameraDevice device = devRef.get();
            if (device == null) {
                sLastError = errRef.get() != null ? errRef.get() : "openCamera returned null";
                Log.w(TAG, "start failed: " + sLastError);
                return false;
            }

            final CountDownLatch sessLatch = new CountDownLatch(1);
            final AtomicReference<CameraConstrainedHighSpeedCaptureSession> sessRef = new AtomicReference<>();
            final AtomicReference<String> sessErr = new AtomicReference<>();

            try {
                final OutputConfiguration outCfg = new OutputConfiguration(surface);
                final SessionConfiguration sessCfg = new SessionConfiguration(
                        SessionConfiguration.SESSION_HIGH_SPEED,
                        Collections.singletonList(outCfg),
                        executor,
                        new CameraCaptureSession.StateCallback() {
                            @Override
                            public void onConfigured(CameraCaptureSession session) {
                                if (session instanceof CameraConstrainedHighSpeedCaptureSession) {
                                    sessRef.set((CameraConstrainedHighSpeedCaptureSession) session);
                                } else {
                                    sessErr.set("session is not CameraConstrainedHighSpeedCaptureSession");
                                    try {
                                        session.close();
                                    } catch (Throwable ignored) {
                                    }
                                }
                                sessLatch.countDown();
                            }

                            @Override
                            public void onConfigureFailed(CameraCaptureSession session) {
                                sessErr.set("high-speed session configure failed");
                                sessLatch.countDown();
                            }
                        });
                device.createCaptureSession(sessCfg);
            } catch (Throwable t) {
                sLastError = "createCaptureSession(HIGH_SPEED) threw: " + t.getMessage();
                Log.e(TAG, sLastError, t);
                safeCloseDevice(device);
                return false;
            }

            try {
                if (!sessLatch.await(TIMEOUT_MS, TimeUnit.MILLISECONDS)) {
                    sLastError = "createCaptureSession(HIGH_SPEED) timed out";
                    Log.w(TAG, sLastError);
                    safeCloseDevice(device);
                    return false;
                }
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
                sLastError = "createCaptureSession(HIGH_SPEED) interrupted";
                safeCloseDevice(device);
                return false;
            }

            final CameraConstrainedHighSpeedCaptureSession hsSession = sessRef.get();
            if (hsSession == null) {
                sLastError = sessErr.get() != null ? sessErr.get() : "high-speed session null";
                Log.w(TAG, "start failed: " + sLastError);
                safeCloseDevice(device);
                return false;
            }

            try {
                final CaptureRequest.Builder builder = device.createCaptureRequest(CameraDevice.TEMPLATE_RECORD);
                builder.addTarget(surface);
                builder.set(CaptureRequest.CONTROL_MODE, CaptureRequest.CONTROL_MODE_AUTO);
                builder.set(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, new Range<>(fpsLo, fpsHi));
                final List<CaptureRequest> burst = hsSession.createHighSpeedRequestList(builder.build());
                hsSession.setRepeatingBurst(burst, null, handler);
            } catch (Throwable t) {
                sLastError = "setRepeatingBurst(" + fpsLo + "-" + fpsHi + ") threw: " + t.getMessage();
                Log.e(TAG, sLastError, t);
                safeCloseSession(hsSession);
                safeCloseDevice(device);
                return false;
            }

            sDevice = device;
            sSession = hsSession;
            sSurface = surface;
            Log.i(TAG, "high-speed capture started: camera=" + cameraId + " fps=" + fpsLo + "-" + fpsHi);
            return true;
        }
    }

    public static void stop(String reason) {
        synchronized (LOCK) {
            stopLocked(reason);
        }
    }

    private static void stopLocked(String reason) {
        final CameraConstrainedHighSpeedCaptureSession sess = sSession;
        final CameraDevice dev = sDevice;
        final Surface surf = sSurface;
        sSession = null;
        sDevice = null;
        sSurface = null;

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
        if (sess != null || dev != null) {
            Log.i(TAG, "high-speed capture stopped (" + (reason != null ? reason : "") + ")");
        }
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
