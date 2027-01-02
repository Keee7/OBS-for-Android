/* SPDX-License-Identifier: GPL-2.0-or-later */
package com.obsproject.studio;

import android.annotation.SuppressLint;
import android.content.Context;
import android.graphics.ImageFormat;
import android.hardware.camera2.CameraAccessException;
import android.hardware.camera2.CameraCaptureSession;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraConstrainedHighSpeedCaptureSession;
import android.hardware.camera2.CameraDevice;
import android.hardware.camera2.CameraManager;
import android.hardware.camera2.CaptureRequest;
import android.hardware.camera2.params.DynamicRangeProfiles;
import android.hardware.camera2.params.OutputConfiguration;
import android.hardware.camera2.params.SessionConfiguration;
import android.hardware.camera2.params.StreamConfigurationMap;
import android.os.Build;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.SystemClock;
import android.util.Log;
import android.util.Range;
import android.util.Size;
import android.util.SizeF;
import android.view.Surface;

import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.Executor;
import java.util.concurrent.atomic.AtomicLong;

/**
 * Unified, non-blocking, per-session Java Camera2 bridge for both regular and constrained high-speed sessions.
 *
 * Each start() allocates an independent session ID and passes camera Open/Close ownership through a per-camera
 * Handler slot so switches and retries never race against an asynchronous CameraDevice.onClosed().
 * Camera enumeration, capability queries, openCamera(), and createCaptureSession() all run via official
 * Java Camera2 APIs without linking libcamera2ndk.
 */
public final class ObsCameraHost {
    private static final String TAG = "ObsCamera";

    // Path bitmask constants kept in sync with camera2-jni.h
    public static final int PATH_GPU_PRIVATE = 1 << 0;
    public static final int PATH_GPU_YUV = 1 << 1;
    public static final int PATH_HIGH_SPEED = 1 << 2;
    public static final int PATH_CPU_YUV = 1 << 3;

    // HDR capability bitmask & dynamic range enum kept in sync with camera2-jni.h
    public static final int HDR_HLG10 = 1 << 0;
    public static final int HDR_HDR10 = 1 << 1;

    public static final int DR_SDR = 0;
    public static final int DR_HLG10 = 1;
    public static final int DR_HDR10 = 2;

    // Keep these values in sync with camera2_session_state.
    private static final int STARTING = 0;
    private static final int CAPTURING = 3;
    private static final int FAILURE_RETRY = 1;
    private static final int FAILURE_OUTPUT = 2;
    private static final int FAILURE_CONFLICT = 4;
    private static final int FAILURE_LEASE_WAIT = 5;
    private static final int QUEUED = 6;

    private static final long CONFLICT_LEASE_MS = 30_000L;
    private static final long EVICTION_WINDOW_MS = 3_000L;

    private static final Object THREAD_LOCK = new Object();
    private static HandlerThread sThread;
    private static Handler sHandler;

    private static final Object CACHE_LOCK = new Object();
    private static volatile String[] sCameraListCache;
    private static String[] sLastRawIds;
    private static volatile Set<Set<String>> sConcurrentIdsCache;
    private static boolean sAvailabilityRegistered = false;
    private static final ConcurrentHashMap<String, int[]> MODE_CACHE = new ConcurrentHashMap<>();

    private static final AtomicLong NEXT_ID = new AtomicLong(0);
    private static final ConcurrentHashMap<Long, SessionState> SESSIONS = new ConcurrentHashMap<>();

    // Only the camera Handler accesses these maps/sets. Keep the owner until CameraDevice.onClosed().
    private static final Map<String, SessionState> OWNERS = new HashMap<>();
    private static final Map<String, SessionState> PENDING = new HashMap<>();
    private static final List<SessionState> WAITING_CONFLICT = new ArrayList<>();
    private static final Map<String, Long> CONFLICT_LEASES_MS = new HashMap<>();
    private static final Set<String> EVICTION_CONFLICT_PAIRS = new HashSet<>();
    private static long sLeaseWakeupAtMs = 0L;

    private static final class SessionState {
        final long id;
        final String cameraId;
        final CameraManager manager;
        final int fpsLo;
        final int fpsHi;
        final boolean highSpeed;
        final boolean fpsIsSessionKey;
        final int dynamicRange;
        final Object lock = new Object();

        Surface surface;
        CameraDevice device;
        CameraCaptureSession session;
        float zoomRatio;
        int openAttempt = 0;
        long openStartedAtMs = 0L;
        volatile boolean active;
        volatile boolean closed = false;
        volatile int state = STARTING;
        volatile String error = "";

        SessionState(long id, CameraManager manager, String cameraId, Surface surface, int fpsLo, int fpsHi,
                boolean highSpeed, boolean fpsIsSessionKey, float zoomRatio, int dynamicRange, boolean active) {
            this.id = id;
            this.manager = manager;
            this.cameraId = cameraId;
            this.surface = surface;
            this.fpsLo = fpsLo;
            this.fpsHi = fpsHi;
            this.highSpeed = highSpeed;
            this.fpsIsSessionKey = fpsIsSessionKey;
            this.zoomRatio = zoomRatio > 0.0f ? zoomRatio : 1.0f;
            this.dynamicRange = dynamicRange;
            this.active = active;
        }
    }

    private ObsCameraHost() {}

    private static native void nativeOnSessionState(long sessionId, int state);

    private static boolean isTerminalState(int state) {
        return state == FAILURE_RETRY || state == FAILURE_OUTPUT
                || state == FAILURE_CONFLICT || state == FAILURE_LEASE_WAIT;
    }

    // Publish while holding st.lock so stop() can discard the native entry
    // after every in-flight notification for this session is complete.
    private static void markFailedLocked(SessionState st, int failure, String message) {
        if (st.closed || isTerminalState(st.state)) return;
        st.error = message != null ? message : "unknown error";
        publishStateLocked(st, failure);
    }

    private static void publishStateLocked(SessionState st, int state) {
        if (st.closed) return;
        st.state = state;
        try {
            nativeOnSessionState(st.id, state);
        } catch (UnsatisfiedLinkError ignored) {
            // Older native hosts read getState() directly.
        }
    }

    private static Handler ensureHandler() {
        synchronized (THREAD_LOCK) {
            if (sThread == null || !sThread.isAlive()) {
                sThread = new HandlerThread("ObsCamera");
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

    public static int getState(long sessionId) {
        final SessionState st = SESSIONS.get(sessionId);
        return st == null ? FAILURE_RETRY : st.state;
    }

    private static void invalidateCacheIfIdListChanged(CameraManager manager) {
        try {
            final String[] currentIds = manager.getCameraIdList();
            synchronized (CACHE_LOCK) {
                if (sLastRawIds != null && Arrays.equals(sLastRawIds, currentIds)) {
                    return;
                }
                sCameraListCache = null;
                sConcurrentIdsCache = null;
                sLastRawIds = currentIds;
                MODE_CACHE.clear();
            }
        } catch (Throwable ignored) {
        }
    }

    private static void ensureAvailabilityCallback(CameraManager manager) {
        synchronized (CACHE_LOCK) {
            if (sAvailabilityRegistered) {
                return;
            }
            sAvailabilityRegistered = true;
        }
        try {
            manager.registerAvailabilityCallback(new CameraManager.AvailabilityCallback() {
                @Override
                public void onCameraAvailable(String cameraId) {
                    invalidateCacheIfIdListChanged(manager);
                }

                @Override
                public void onCameraUnavailable(String cameraId) {
                    invalidateCacheIfIdListChanged(manager);
                }
            }, ensureHandler());
        } catch (Throwable t) {
            synchronized (CACHE_LOCK) {
                sAvailabilityRegistered = false;
            }
            Log.w(TAG, "registerAvailabilityCallback failed: " + t.getMessage());
        }
    }

    /**
     * Enumerates available cameras via Java CameraManager (cached until camera ID list changes).
     * Each entry is formatted as: id\tfacing\torientation\tfocal35mm\tlogicalMulti\tzoomMin\tzoomMax\thdrMask
     * Returns null if CameraManager cannot be queried.
     */
    public static String[] listCameras(Context ctx) {
        if (ctx == null) {
            return null;
        }
        final String[] cached = sCameraListCache;
        if (cached != null) {
            return cached;
        }
        try {
            final CameraManager manager = (CameraManager) ctx.getSystemService(Context.CAMERA_SERVICE);
            if (manager == null) {
                return null;
            }
            ensureAvailabilityCallback(manager);
            final String[] ids = manager.getCameraIdList();
            if (ids == null) {
                return null;
            }
            final String[] out = new String[ids.length];
            for (int i = 0; i < ids.length; i++) {
                final String id = ids[i] != null ? ids[i] : "";
                int facing = -1;
                int orientation = -1;
                int focal35mm = 0;
                int logicalMulti = 0;
                float zoomMin = 1.0f;
                float zoomMax = 1.0f;
                int hdrMask = 0;
                try {
                    final CameraCharacteristics chars = manager.getCameraCharacteristics(id);
                    final Integer facingVal = chars.get(CameraCharacteristics.LENS_FACING);
                    if (facingVal != null) {
                        facing = facingVal;
                    }
                    final Integer orientVal = chars.get(CameraCharacteristics.SENSOR_ORIENTATION);
                    if (orientVal != null) {
                        orientation = orientVal;
                    }
                    final float[] focals = chars.get(CameraCharacteristics.LENS_INFO_AVAILABLE_FOCAL_LENGTHS);
                    final SizeF phys = chars.get(CameraCharacteristics.SENSOR_INFO_PHYSICAL_SIZE);
                    if (focals != null && focals.length >= 1 && focals[0] > 0.0f && phys != null
                            && phys.getWidth() > 0.0f && phys.getHeight() > 0.0f) {
                        final double diag = Math.hypot(phys.getWidth(), phys.getHeight());
                        if (diag > 0.1) {
                            focal35mm = (int) Math.round((double) focals[0] * 43.2666 / diag);
                        }
                    }
                    boolean hasTenBit = false;
                    final int[] caps = chars.get(CameraCharacteristics.REQUEST_AVAILABLE_CAPABILITIES);
                    if (caps != null) {
                        for (int cap : caps) {
                            if (cap == CameraCharacteristics.REQUEST_AVAILABLE_CAPABILITIES_LOGICAL_MULTI_CAMERA) {
                                logicalMulti = 1;
                            }
                            if (Build.VERSION.SDK_INT >= 33
                                    && cap == CameraCharacteristics.REQUEST_AVAILABLE_CAPABILITIES_DYNAMIC_RANGE_TEN_BIT) {
                                hasTenBit = true;
                            }
                        }
                    }
                    if (Build.VERSION.SDK_INT >= 33 && hasTenBit) {
                        final DynamicRangeProfiles drp =
                                chars.get(CameraCharacteristics.REQUEST_AVAILABLE_DYNAMIC_RANGE_PROFILES);
                        if (drp != null) {
                            final java.util.Set<Long> supported = drp.getSupportedProfiles();
                            if (supported != null) {
                                if (supported.contains(DynamicRangeProfiles.HLG10)) {
                                    hdrMask |= HDR_HLG10;
                                }
                                if (supported.contains(DynamicRangeProfiles.HDR10)) {
                                    hdrMask |= HDR_HDR10;
                                }
                            }
                        }
                    }
                    if (Build.VERSION.SDK_INT >= 30) {
                        final Range<Float> zrange = chars.get(CameraCharacteristics.CONTROL_ZOOM_RATIO_RANGE);
                        if (zrange != null && zrange.getLower() != null && zrange.getUpper() != null
                                && zrange.getLower() > 0.0f && zrange.getUpper() >= zrange.getLower()) {
                            zoomMin = zrange.getLower();
                            zoomMax = zrange.getUpper();
                        }
                    }
                } catch (Throwable t) {
                    Log.w(TAG, "listCameras(" + id + ") characteristics failed: " + t.getMessage());
                }
                out[i] = String.format(Locale.US, "%s\t%d\t%d\t%d\t%d\t%.4f\t%.4f\t%d",
                        id, facing, orientation, focal35mm, logicalMulti, zoomMin, zoomMax, hdrMask);
            }
            synchronized (CACHE_LOCK) {
                sLastRawIds = ids;
                sCameraListCache = out;
            }
            return out;
        } catch (Throwable t) {
            Log.w(TAG, "listCameras failed: " + t.getMessage());
            return null;
        }
    }

    private static final class SizeCap {
        final int w;
        final int h;
        boolean hasPrivate;
        boolean hasYuv;
        int maxPrivateFps = Integer.MAX_VALUE;
        int maxYuvFps = Integer.MAX_VALUE;

        SizeCap(int w, int h) {
            this.w = w;
            this.h = h;
        }
    }

    private static final class ModeEntry {
        final int w;
        final int h;
        final int lo;
        final int hi;
        int mask;

        ModeEntry(int w, int h, int lo, int hi, int mask) {
            this.w = w;
            this.h = h;
            this.lo = lo;
            this.hi = hi;
            this.mask = mask;
        }
    }

    private static int queryMaxFps(StreamConfigurationMap map, int format, Size sz) {
        try {
            final long minDurNs = map.getOutputMinFrameDuration(format, sz);
            if (minDurNs > 0L) {
                return Math.max(1, (int) Math.round(1_000_000_000.0 / (double) minDurNs));
            }
        } catch (Throwable ignored) {
        }
        return Integer.MAX_VALUE;
    }

    private static void mergeMode(Map<String, ModeEntry> modes, int w, int h, int lo, int hi, int mask) {
        if (mask == 0 || w <= 0 || h <= 0) {
            return;
        }
        final String key = w + "x" + h + "@" + lo + "-" + hi;
        final ModeEntry existing = modes.get(key);
        if (existing != null) {
            existing.mask |= mask;
        } else {
            modes.put(key, new ModeEntry(w, h, lo, hi, mask));
        }
    }

    /**
     * Builds the normalized executable mode table combining ImageFormat.PRIVATE, ImageFormat.YUV_420_888,
     * getOutputMinFrameDuration(), AE FPS ranges, constrained high-speed configs, and session-key support.
     * Layout: [numModes, fpsIsSessionKey, w0, h0, lo0, hi0, mask0, ...]
     */
    public static int[] getCameraModes(Context ctx, String cameraId) {
        if (ctx == null || cameraId == null || cameraId.isEmpty()) {
            return new int[0];
        }
        final int[] cached = MODE_CACHE.get(cameraId);
        if (cached != null) {
            return cached;
        }
        try {
            final CameraManager manager = (CameraManager) ctx.getSystemService(Context.CAMERA_SERVICE);
            if (manager == null) {
                return new int[0];
            }
            ensureAvailabilityCallback(manager);
            final CameraCharacteristics chars = manager.getCameraCharacteristics(cameraId);
            final StreamConfigurationMap map = chars.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP);

            final Map<Long, SizeCap> sizeCaps = new LinkedHashMap<>();
            if (map != null) {
                final Size[] privSizes = map.getOutputSizes(ImageFormat.PRIVATE);
                if (privSizes != null) {
                    for (Size sz : privSizes) {
                        if (sz != null && sz.getWidth() > 0 && sz.getHeight() > 0) {
                            final long key = (((long) sz.getWidth()) << 32) | (sz.getHeight() & 0xffffffffL);
                            SizeCap cap = sizeCaps.get(key);
                            if (cap == null) {
                                cap = new SizeCap(sz.getWidth(), sz.getHeight());
                                sizeCaps.put(key, cap);
                            }
                            cap.hasPrivate = true;
                            cap.maxPrivateFps = queryMaxFps(map, ImageFormat.PRIVATE, sz);
                        }
                    }
                }
                final Size[] yuvSizes = map.getOutputSizes(ImageFormat.YUV_420_888);
                if (yuvSizes != null) {
                    for (Size sz : yuvSizes) {
                        if (sz != null && sz.getWidth() > 0 && sz.getHeight() > 0) {
                            final long key = (((long) sz.getWidth()) << 32) | (sz.getHeight() & 0xffffffffL);
                            SizeCap cap = sizeCaps.get(key);
                            if (cap == null) {
                                cap = new SizeCap(sz.getWidth(), sz.getHeight());
                                sizeCaps.put(key, cap);
                            }
                            cap.hasYuv = true;
                            cap.maxYuvFps = queryMaxFps(map, ImageFormat.YUV_420_888, sz);
                        }
                    }
                }
            }

            final Range<Integer>[] aeRanges = chars.get(CameraCharacteristics.CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES);
            final Map<String, ModeEntry> modeMap = new LinkedHashMap<>();
            for (SizeCap cap : sizeCaps.values()) {
                final int outputPaths = (cap.hasPrivate ? PATH_GPU_PRIVATE : 0)
                        | (cap.hasYuv ? (PATH_GPU_YUV | PATH_CPU_YUV) : 0);
                int pathsWithAe = 0;
                if (aeRanges != null) {
                    for (Range<Integer> r : aeRanges) {
                        if (r == null || r.getLower() == null || r.getUpper() == null) {
                            continue;
                        }
                        final int lo = r.getLower();
                        final int hi = r.getUpper();
                        if (lo <= 0 || hi < lo) {
                            continue;
                        }
                        int mask = 0;
                        if (cap.hasPrivate && hi <= cap.maxPrivateFps) {
                            mask |= PATH_GPU_PRIVATE;
                        }
                        if (cap.hasYuv && hi <= cap.maxYuvFps) {
                            mask |= PATH_GPU_YUV | PATH_CPU_YUV;
                        }
                        mergeMode(modeMap, cap.w, cap.h, lo, hi, mask);
                        pathsWithAe |= mask;
                    }
                }
                // A frame-rate range can fit one output format without fitting the other.
                mergeMode(modeMap, cap.w, cap.h, 0, 0, outputPaths & ~pathsWithAe);
            }

            if (map != null) {
                final Size[] hsSizes = map.getHighSpeedVideoSizes();
                if (hsSizes != null) {
                    for (Size sz : hsSizes) {
                        if (sz == null || sz.getWidth() <= 0 || sz.getHeight() <= 0) {
                            continue;
                        }
                        final Range<Integer>[] ranges = map.getHighSpeedVideoFpsRangesFor(sz);
                        if (ranges == null) {
                            continue;
                        }
                        for (Range<Integer> r : ranges) {
                            if (r != null && r.getLower() != null && r.getUpper() != null) {
                                final int lo = r.getLower();
                                final int hi = r.getUpper();
                                if (lo > 0 && hi >= 60 && lo <= hi) {
                                    mergeMode(modeMap, sz.getWidth(), sz.getHeight(), lo, hi, PATH_HIGH_SPEED);
                                }
                            }
                        }
                    }
                }
            }

            final List<ModeEntry> modes = new ArrayList<>(modeMap.values());
            Collections.sort(modes, (a, b) -> {
                final long areaA = (long) a.w * (long) a.h;
                final long areaB = (long) b.w * (long) b.h;
                if (areaA != areaB) {
                    return Long.compare(areaB, areaA);
                }
                if (a.w != b.w) {
                    return Integer.compare(b.w, a.w);
                }
                if (a.hi != b.hi) {
                    return Integer.compare(a.hi, b.hi);
                }
                return Integer.compare(a.lo, b.lo);
            });

            int fpsIsSessionKey = 0;
            if (Build.VERSION.SDK_INT >= 28) {
                final List<CaptureRequest.Key<?>> sessionKeys = chars.getAvailableSessionKeys();
                if (sessionKeys != null) {
                    for (CaptureRequest.Key<?> key : sessionKeys) {
                        if (CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE.equals(key)) {
                            fpsIsSessionKey = 1;
                            break;
                        }
                    }
                }
            }

            final int numModes = modes.size();
            final int[] out = new int[2 + numModes * 5];
            out[0] = numModes;
            out[1] = fpsIsSessionKey;
            int idx = 2;
            for (ModeEntry m : modes) {
                out[idx++] = m.w;
                out[idx++] = m.h;
                out[idx++] = m.lo;
                out[idx++] = m.hi;
                out[idx++] = m.mask;
            }
            MODE_CACHE.put(cameraId, out);
            return out;
        } catch (Throwable t) {
            Log.w(TAG, "getCameraModes(" + cameraId + ") failed: " + t.getMessage());
            return new int[0];
        }
    }

    private static String dynamicRangeName(int dr) {
        if (dr == DR_HLG10) return "HLG10";
        if (dr == DR_HDR10) return "HDR10";
        return "SDR";
    }

    private static String pairKey(String a, String b) {
        return a.compareTo(b) <= 0 ? (a + "\0" + b) : (b + "\0" + a);
    }

    private static boolean isGuaranteedConcurrent(CameraManager manager, String a, String b) {
        if (Build.VERSION.SDK_INT < 30 || manager == null || a == null || b == null || a.equals(b)) {
            return false;
        }
        Set<Set<String>> sets = sConcurrentIdsCache;
        if (sets == null) {
            try {
                sets = manager.getConcurrentCameraIds();
                if (sets != null) {
                    sConcurrentIdsCache = sets;
                }
            } catch (Throwable ignored) {
                return false;
            }
        }
        if (sets == null) {
            return false;
        }
        for (Set<String> group : sets) {
            if (group != null && group.contains(a) && group.contains(b)) {
                return true;
            }
        }
        return false;
    }

    private static boolean hasActiveLease(String key) {
        final Long until = CONFLICT_LEASES_MS.get(key);
        if (until == null) return false;
        if (SystemClock.elapsedRealtime() >= until) {
            CONFLICT_LEASES_MS.remove(key);
            return false;
        }
        return true;
    }

    private static boolean isEvictionConflict(String a, String b) {
        return !a.equals(b) && EVICTION_CONFLICT_PAIRS.contains(pairKey(a, b));
    }

    private static boolean isConflictingPair(String a, String b) {
        if (a.equals(b)) return false;
        final String key = pairKey(a, b);
        return EVICTION_CONFLICT_PAIRS.contains(key) || hasActiveLease(key);
    }

    private static void recordMaxCamerasConflict(String a, String b) {
        if (a == null || b == null || a.equals(b)) return;
        final String key = pairKey(a, b);
        CONFLICT_LEASES_MS.put(key, SystemClock.elapsedRealtime() + CONFLICT_LEASE_MS);
        Log.i(TAG, "recorded transient max-cameras conflict lease (" + CONFLICT_LEASE_MS + "ms): " + a + " <-> " + b);
    }

    // Returns true if added to EVICTION_CONFLICT_PAIRS (indefinite until recovery/background),
    // or false if only recorded as a bounded 30s timed lease (guaranteed-concurrent pair).
    private static boolean recordEvictionConflict(CameraManager manager, String a, String b) {
        if (a == null || b == null || a.equals(b)) return false;
        if (isGuaranteedConcurrent(manager, a, b)) {
            recordMaxCamerasConflict(a, b);
            return false;
        }
        final String key = pairKey(a, b);
        if (EVICTION_CONFLICT_PAIRS.add(key)) {
            Log.i(TAG, "marked camera pair eviction-conflicting until background/recovery: " + a + " <-> " + b);
        }
        return true;
    }

    private static void clearConflictOnConcurrentSuccess(SessionState st) {
        for (SessionState other : OWNERS.values()) {
            if (other == st || other.cameraId.equals(st.cameraId)) continue;
            if (!other.closed && other.state == CAPTURING) {
                final String key = pairKey(st.cameraId, other.cameraId);
                final boolean clearedLease = CONFLICT_LEASES_MS.remove(key) != null;
                final boolean clearedEvict = EVICTION_CONFLICT_PAIRS.remove(key);
                if (clearedLease || clearedEvict) {
                    Log.i(TAG, "cleared camera conflict after confirmed concurrent streaming: "
                            + st.cameraId + " <-> " + other.cameraId);
                }
            }
        }
    }

    private static boolean isSessionLive(SessionState st) {
        return st != null && !st.closed && !isTerminalState(st.state);
    }

    private static void markQueued(SessionState st) {
        synchronized (st.lock) {
            if (!st.closed && !isTerminalState(st.state) && st.state != QUEUED) {
                publishStateLocked(st, QUEUED);
            }
        }
    }

    private static void markStarting(SessionState st) {
        synchronized (st.lock) {
            if (!st.closed && !isTerminalState(st.state) && st.state != STARTING) {
                publishStateLocked(st, STARTING);
            }
        }
    }

    private static void preemptPreviewOwner(SessionState victim, SessionState waiter, int victimFailure) {
        Log.i(TAG, "session#" + victim.id + " (preview camera=" + victim.cameraId
                + ") yielding to active session#" + waiter.id + " (camera=" + waiter.cameraId + ")");
        failSession(victim, victimFailure, "yielded to active camera");
        if (victim.cameraId.equals(waiter.cameraId)) {
            final SessionState oldWaiting = PENDING.put(waiter.cameraId, waiter);
            if (oldWaiting != null && oldWaiting != waiter && !oldWaiting.closed) {
                failSession(oldWaiting, FAILURE_CONFLICT, "yielded to active camera");
            }
        } else if (!WAITING_CONFLICT.contains(waiter)) {
            WAITING_CONFLICT.add(waiter);
        }
        markQueued(waiter);
    }

    private static void drainWaitingConflicts(Handler handler) {
        if (WAITING_CONFLICT.isEmpty()) return;
        final List<SessionState> waiters = new ArrayList<>(WAITING_CONFLICT);
        WAITING_CONFLICT.clear();
        for (SessionState waiter : waiters) {
            if (isSessionLive(waiter)) {
                startOnHandler(waiter, handler);
            }
        }
    }

    /**
     * Starts an asynchronous capture session (regular or constrained high-speed) for one source.
     * Returns a positive session ID immediately without blocking the caller, or 0 on invalid arguments.
     * Ownership of {@code surface} is taken only when returning a non-zero ID.
     */
    @SuppressLint("MissingPermission")
    public static long start(Context ctx, String cameraId, Surface surface, int fpsLo, int fpsHi,
            boolean highSpeed, boolean fpsIsSessionKey, float zoomRatio, int dynamicRange, boolean active) {
        if (ctx == null || cameraId == null || cameraId.isEmpty() || surface == null || !surface.isValid()) {
            Log.w(TAG, "start rejected: invalid arguments (ctx/cameraId/surface)");
            return 0L;
        }
        if (highSpeed) {
            if (fpsLo <= 0 || fpsHi < fpsLo) {
                Log.w(TAG, "start rejected: invalid high-speed fps range " + fpsLo + "-" + fpsHi);
                return 0L;
            }
        } else if ((fpsLo != 0 || fpsHi != 0) && (fpsLo <= 0 || fpsHi < fpsLo)) {
            Log.w(TAG, "start rejected: invalid fps range " + fpsLo + "-" + fpsHi);
            return 0L;
        }
        final int effectiveDr = (highSpeed || Build.VERSION.SDK_INT < 33) ? DR_SDR : dynamicRange;

        final CameraManager manager = (CameraManager) ctx.getSystemService(Context.CAMERA_SERVICE);
        if (manager == null) {
            Log.w(TAG, "start rejected: CameraManager unavailable");
            return 0L;
        }

        final Handler handler = ensureHandler();
        final long id = NEXT_ID.incrementAndGet();
        final SessionState st = new SessionState(
                id, manager, cameraId, surface, fpsLo, fpsHi, highSpeed, fpsIsSessionKey, zoomRatio, effectiveDr,
                active);
        SESSIONS.put(id, st);

        if (!handler.post(() -> startOnHandler(st, handler))) {
            SESSIONS.remove(id);
            return 0L;
        }
        return id;
    }

    /**
     * Updates whether a running session is in the active program output vs preview-only.
     */
    public static void setActive(long sessionId, boolean active) {
        if (sessionId <= 0) {
            return;
        }
        final SessionState st = SESSIONS.get(sessionId);
        if (st == null || st.closed) {
            return;
        }
        st.active = active;
        final Handler handler = ensureHandler();
        handler.post(() -> onActiveChangedOnHandler(st, active, handler));
    }

    /**
     * Clears transient cross-camera conflict caches (e.g., when backgrounded) so devices recover
     * if an external app previously caused temporary contention.
     */
    public static void resetTransientConflicts() {
        ensureHandler().post(() -> {
            CONFLICT_LEASES_MS.clear();
            EVICTION_CONFLICT_PAIRS.clear();
            sLeaseWakeupAtMs = 0L;
        });
    }

    private static void scheduleLeaseWakeup(Handler handler, long expiryMs) {
        if (expiryMs <= 0L) return;
        final long nowMs = SystemClock.elapsedRealtime();
        if (sLeaseWakeupAtMs > nowMs && sLeaseWakeupAtMs <= expiryMs) {
            return;
        }
        sLeaseWakeupAtMs = expiryMs;
        final long delayMs = Math.max(1L, expiryMs - nowMs);
        handler.postDelayed(() -> {
            if (SystemClock.elapsedRealtime() >= sLeaseWakeupAtMs) {
                sLeaseWakeupAtMs = 0L;
            }
            drainWaitingConflicts(handler);
        }, delayMs);
    }

    private static void onActiveChangedOnHandler(SessionState st, boolean active, Handler handler) {
        if (!active) {
            if (OWNERS.get(st.cameraId) == st && isSessionLive(st)) {
                final SessionState pending = PENDING.get(st.cameraId);
                if (pending != null && pending != st && pending.active && isSessionLive(pending)) {
                    preemptPreviewOwner(st, pending, FAILURE_CONFLICT);
                }
            }
            drainWaitingConflicts(handler);
        } else {
            if (PENDING.remove(st.cameraId, st) && isSessionLive(st)) {
                startOnHandler(st, handler);
            } else if (WAITING_CONFLICT.remove(st) && isSessionLive(st)) {
                startOnHandler(st, handler);
            }
        }
    }

    private static void startOnHandler(SessionState st, Handler handler) {
        if (st.closed || isTerminalState(st.state)) return;

        final SessionState owner = OWNERS.get(st.cameraId);
        if (owner != null) {
            final SessionState waiting = PENDING.get(st.cameraId);
            if (st.active && !owner.active && isSessionLive(owner)) {
                preemptPreviewOwner(owner, st, FAILURE_CONFLICT);
            } else if (st.active && owner.active && isSessionLive(owner)) {
                // Outgoing active session on same camera during a Fade transition: queue until it steps down/closes.
                if (waiting != null && waiting != st && !waiting.closed && waiting.active) {
                    failSession(st, FAILURE_CONFLICT, "camera busy: " + st.cameraId);
                } else {
                    if (waiting != null && waiting != st && !waiting.closed && !waiting.active) {
                        failSession(waiting, FAILURE_CONFLICT, "yielded to active camera");
                    }
                    PENDING.put(st.cameraId, st);
                    markQueued(st);
                }
            } else if (isSessionLive(owner)
                    || (waiting != null && waiting != st && !waiting.closed && (!st.active || waiting.active))) {
                failSession(st, FAILURE_CONFLICT, "camera busy: " + st.cameraId);
            } else {
                if (waiting != null && waiting != st && !waiting.closed && st.active && !waiting.active) {
                    failSession(waiting, FAILURE_CONFLICT, "yielded to active camera");
                }
                PENDING.put(st.cameraId, st);
                markQueued(st);
            }
            return;
        }

        // Cross-camera known conflict check (covers both active Fade overlap and preview-vs-preview).
        SessionState activeConflict = null;
        SessionState previewConflict = null;
        for (SessionState other : OWNERS.values()) {
            if (other == st || other.cameraId.equals(st.cameraId) || !isSessionLive(other)) continue;
            if (!isConflictingPair(other.cameraId, st.cameraId)) continue;
            if (other.active) {
                if (activeConflict == null) activeConflict = other;
            } else if (previewConflict == null) {
                previewConflict = other;
            }
        }

        if (st.active) {
            if (activeConflict != null) {
                // Dual-active during Fade on a conflicting pair: queue without evicting outgoing Program.
                if (!WAITING_CONFLICT.contains(st)) {
                    WAITING_CONFLICT.add(st);
                }
                markQueued(st);
                // If blocked only by a timed lease (not an indefinite eviction pair), wake when the lease expires.
                long earliestLeaseExpiry = 0L;
                for (SessionState other : OWNERS.values()) {
                    if (other == st || other.cameraId.equals(st.cameraId) || !other.active || !isSessionLive(other)) {
                        continue;
                    }
                    if (isEvictionConflict(other.cameraId, st.cameraId)) {
                        earliestLeaseExpiry = 0L;
                        break;
                    }
                    final Long until = CONFLICT_LEASES_MS.get(pairKey(other.cameraId, st.cameraId));
                    if (until != null && (earliestLeaseExpiry == 0L || until < earliestLeaseExpiry)) {
                        earliestLeaseExpiry = until;
                    }
                }
                if (earliestLeaseExpiry > 0L) {
                    scheduleLeaseWakeup(handler, earliestLeaseExpiry);
                }
                return;
            }
            if (previewConflict != null) {
                final int victimFailure = isEvictionConflict(previewConflict.cameraId, st.cameraId)
                        ? FAILURE_CONFLICT
                        : FAILURE_LEASE_WAIT;
                preemptPreviewOwner(previewConflict, st, victimFailure);
                return;
            }
        } else {
            final SessionState blocker = activeConflict != null ? activeConflict : previewConflict;
            if (blocker != null) {
                final int failureCode = isEvictionConflict(blocker.cameraId, st.cameraId)
                        ? FAILURE_CONFLICT
                        : FAILURE_LEASE_WAIT;
                failSession(st, failureCode,
                        "concurrent camera busy while camera " + blocker.cameraId + " is open");
                return;
            }
        }

        OWNERS.put(st.cameraId, st);
        markStarting(st);
        openAsync(st, handler);
    }

    private static void releaseOwner(SessionState st, Handler handler) {
        if (!OWNERS.remove(st.cameraId, st)) return;
        final SessionState next = PENDING.remove(st.cameraId);
        if (next != null) startOnHandler(next, handler);
        drainWaitingConflicts(handler);
    }

    @SuppressLint("MissingPermission")
    private static void openAsync(SessionState st, Handler handler) {
        if (st.closed || isTerminalState(st.state)) {
            releaseOwner(st, handler);
            return;
        }
        final int attempt = ++st.openAttempt;
        st.openStartedAtMs = SystemClock.elapsedRealtime();
        try {
            st.manager.openCamera(st.cameraId, new CameraDevice.StateCallback() {
                @Override
                public void onOpened(CameraDevice camera) {
                    if (st.openAttempt != attempt) {
                        safeCloseDevice(camera);
                        return;
                    }
                    Surface targetSurface;
                    synchronized (st.lock) {
                        if (st.closed || isTerminalState(st.state)) {
                            safeCloseDevice(camera);
                            return;
                        }
                        st.device = camera;
                        targetSurface = st.surface;
                    }
                    if (targetSurface == null || !targetSurface.isValid()) {
                        failSession(st, FAILURE_OUTPUT, "surface invalidated before configure");
                        return;
                    }
                    configureSessionAsync(st, camera, targetSurface, handler);
                }

                @Override
                public void onDisconnected(CameraDevice camera) {
                    if (st.openAttempt != attempt) {
                        safeCloseDevice(camera);
                        return;
                    }
                    final boolean wasLive;
                    synchronized (st.lock) {
                        wasLive = !st.closed && !isTerminalState(st.state);
                        if (st.device == camera) {
                            st.device = null;
                        }
                        safeCloseDevice(camera);
                    }
                    if (!wasLive) {
                        if (camera == null) {
                            releaseOwner(st, handler);
                        }
                        return;
                    }
                    Log.w(TAG, "session#" + st.id + " camera disconnected: " + st.cameraId);
                    int selfFailure = FAILURE_RETRY;
                    String selfReason = "camera disconnected";
                    final long nowMs = SystemClock.elapsedRealtime();
                    for (SessionState other : new ArrayList<>(OWNERS.values())) {
                        if (other != st && !other.cameraId.equals(st.cameraId)
                                && isSessionLive(other)
                                && other.openStartedAtMs > 0L
                                && (nowMs - other.openStartedAtMs) <= EVICTION_WINDOW_MS) {
                            final boolean evictionPair = recordEvictionConflict(st.manager, st.cameraId, other.cameraId);
                            if (st.active && !other.active) {
                                final int victimFailure = evictionPair ? FAILURE_CONFLICT : FAILURE_LEASE_WAIT;
                                Log.w(TAG, "session#" + st.id + " (active) disconnected within "
                                        + (nowMs - other.openStartedAtMs) + "ms of preview session#"
                                        + other.id + " (" + other.cameraId + "); yielding preview");
                                failSession(other, victimFailure,
                                        "concurrent camera unsupported while camera " + st.cameraId + " is active");
                            } else if (!st.active) {
                                // Preview-only session evicted by another session: park cleanly without ping-pong.
                                selfFailure = evictionPair ? FAILURE_CONFLICT : FAILURE_LEASE_WAIT;
                                selfReason = "concurrent camera busy while camera " + other.cameraId + " is open";
                                Log.w(TAG, "session#" + st.id + " (preview) evicted within "
                                        + (nowMs - other.openStartedAtMs) + "ms by session#"
                                        + other.id + " (" + other.cameraId + "); parking preview");
                            }
                        }
                    }
                    synchronized (st.lock) {
                        markFailedLocked(st, selfFailure, selfReason);
                    }
                    if (camera == null) {
                        releaseOwner(st, handler);
                    }
                }

                @Override
                public void onError(CameraDevice camera, int error) {
                    if (st.openAttempt != attempt) {
                        safeCloseDevice(camera);
                        return;
                    }
                    final boolean wasLive;
                    synchronized (st.lock) {
                        wasLive = !st.closed && !isTerminalState(st.state);
                        if (st.device == camera) {
                            st.device = null;
                        }
                        safeCloseDevice(camera);
                    }
                    if (!wasLive) {
                        if (camera == null) {
                            releaseOwner(st, handler);
                        }
                        return;
                    }
                    Log.w(TAG, "session#" + st.id + " camera error=" + error + " id=" + st.cameraId);
                    int selfFailure = FAILURE_RETRY;
                    if (error == CameraDevice.StateCallback.ERROR_MAX_CAMERAS_IN_USE) {
                        boolean sawOther = false;
                        for (SessionState other : new ArrayList<>(OWNERS.values())) {
                            if (other != st && !other.cameraId.equals(st.cameraId) && isSessionLive(other)) {
                                sawOther = true;
                                recordMaxCamerasConflict(st.cameraId, other.cameraId);
                                if (st.active && !other.active) {
                                    failSession(other, FAILURE_LEASE_WAIT, "yielded to active camera");
                                }
                            }
                        }
                        if (!st.active && sawOther) {
                            selfFailure = FAILURE_LEASE_WAIT;
                        }
                    }
                    synchronized (st.lock) {
                        markFailedLocked(st, selfFailure, "camera error=" + error);
                    }
                    if (camera == null) {
                        releaseOwner(st, handler);
                    }
                }

                @Override
                public void onClosed(CameraDevice camera) {
                    if (st.openAttempt != attempt) {
                        return;
                    }
                    releaseOwner(st, handler);
                }
            }, handler);
        } catch (CameraAccessException e) {
            int selfFailure = FAILURE_RETRY;
            if (e.getReason() == CameraAccessException.MAX_CAMERAS_IN_USE) {
                SessionState previewVictim = null;
                boolean sawOther = false;
                for (SessionState other : OWNERS.values()) {
                    if (other != st && !other.cameraId.equals(st.cameraId) && isSessionLive(other)) {
                        sawOther = true;
                        recordMaxCamerasConflict(st.cameraId, other.cameraId);
                        if (st.active && !other.active && previewVictim == null) {
                            previewVictim = other;
                        }
                    }
                }
                if (previewVictim != null && OWNERS.remove(st.cameraId, st)) {
                    // Invalidate any stale async StateCallback from this failed openCamera() call.
                    ++st.openAttempt;
                    preemptPreviewOwner(previewVictim, st, FAILURE_LEASE_WAIT);
                    return;
                }
                if (!st.active && sawOther) {
                    selfFailure = FAILURE_LEASE_WAIT;
                }
            }
            ++st.openAttempt;
            failSession(st, selfFailure, "openCamera threw: " + e.getMessage());
            releaseOwner(st, handler);
        } catch (RuntimeException e) {
            ++st.openAttempt;
            failSession(st, FAILURE_RETRY, "openCamera threw: " + e.getMessage());
            releaseOwner(st, handler);
        }
    }

    private static void configureSessionAsync(SessionState st, CameraDevice device, Surface surface, Handler handler) {
        final Executor executor = handler::post;
        try {
            final OutputConfiguration outCfg = new OutputConfiguration(surface);
            if (Build.VERSION.SDK_INT >= 33 && !st.highSpeed && st.dynamicRange != DR_SDR) {
                final long profile = (st.dynamicRange == DR_HDR10)
                        ? DynamicRangeProfiles.HDR10
                        : DynamicRangeProfiles.HLG10;
                outCfg.setDynamicRangeProfile(profile);
            }
            final int sessionType = st.highSpeed
                    ? SessionConfiguration.SESSION_HIGH_SPEED
                    : SessionConfiguration.SESSION_REGULAR;
            final SessionConfiguration sessCfg = new SessionConfiguration(
                    sessionType,
                    Collections.singletonList(outCfg),
                    executor,
                    new CameraCaptureSession.StateCallback() {
                        @Override
                        public void onConfigured(CameraCaptureSession session) {
                            if (st.highSpeed && !(session instanceof CameraConstrainedHighSpeedCaptureSession)) {
                                safeCloseSession(session);
                                failSession(st, FAILURE_OUTPUT, "session is not CameraConstrainedHighSpeedCaptureSession");
                                return;
                            }
                            CameraDevice dev;
                            Surface surf;
                            synchronized (st.lock) {
                                if (st.closed || st.device != device) {
                                    safeCloseSession(session);
                                    return;
                                }
                                st.session = session;
                                dev = st.device;
                                surf = st.surface;
                            }
                            if (dev == null || surf == null || !surf.isValid()) {
                                failSession(st, FAILURE_OUTPUT, "device/surface gone before repeating request");
                                return;
                            }
                            try {
                                submitRepeating(st, session, dev, surf, handler);
                                synchronized (st.lock) {
                                    if (st.closed || st.session != session) return;
                                    publishStateLocked(st, CAPTURING);
                                }
                                clearConflictOnConcurrentSuccess(st);
                                Log.i(TAG, "session#" + st.id + (st.highSpeed ? " high-speed" : " regular")
                                        + " capture started: camera=" + st.cameraId
                                        + " fps=" + st.fpsLo + "-" + st.fpsHi
                                        + " dr=" + dynamicRangeName(st.dynamicRange));
                            } catch (CameraAccessException | RuntimeException e) {
                                failSession(st, failureForRequest(e),
                                        "repeating(" + st.fpsLo + "-" + st.fpsHi + ") threw: " + e.getMessage());
                            }
                        }

                        @Override
                        public void onConfigureFailed(CameraCaptureSession session) {
                            safeCloseSession(session);
                            failSession(st, FAILURE_OUTPUT,
                                    (st.highSpeed ? "high-speed" : "regular") + " session configure failed");
                        }
                    });
            if (!st.highSpeed && st.fpsIsSessionKey && st.fpsLo > 0 && st.fpsHi >= st.fpsLo) {
                try {
                    final CaptureRequest.Builder sp = device.createCaptureRequest(CameraDevice.TEMPLATE_RECORD);
                    sp.set(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, new Range<>(st.fpsLo, st.fpsHi));
                    sessCfg.setSessionParameters(sp.build());
                } catch (Throwable t) {
                    Log.w(TAG, "session#" + st.id + " setSessionParameters failed: " + t.getMessage());
                }
            }
            device.createCaptureSession(sessCfg);
        } catch (CameraAccessException | RuntimeException e) {
            failSession(st, failureForRequest(e),
                    "createCaptureSession(" + (st.highSpeed ? "HIGH_SPEED" : "REGULAR")
                            + ") threw: " + e.getMessage());
        }
    }

    private static int failureForRequest(Exception e) {
        return e instanceof IllegalArgumentException ? FAILURE_OUTPUT : FAILURE_RETRY;
    }

    private static void failSession(SessionState st, int failure, String msg) {
        synchronized (st.lock) {
            if (st.closed || isTerminalState(st.state)) return;
            if (st.session != null) safeCloseSession(st.session);
            if (st.device != null) safeCloseDevice(st.device);
            st.session = null;
            st.device = null;
            markFailedLocked(st, failure, msg);
        }
        Log.w(TAG, "session#" + st.id + " failed (" + st.cameraId + " " + st.fpsLo + "-" + st.fpsHi + "): " + msg);
    }

    private static void submitRepeating(SessionState st, CameraCaptureSession session,
            CameraDevice dev, Surface surf, Handler handler) throws CameraAccessException {
        final float zoom;
        synchronized (st.lock) {
            if (st.closed || st.session != session) {
                return;
            }
            zoom = st.zoomRatio;
        }
        final CaptureRequest.Builder builder = dev.createCaptureRequest(CameraDevice.TEMPLATE_RECORD);
        builder.addTarget(surf);
        builder.set(CaptureRequest.CONTROL_MODE, CaptureRequest.CONTROL_MODE_AUTO);
        if (st.fpsHi > 0 && st.fpsLo > 0) {
            builder.set(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, new Range<>(st.fpsLo, st.fpsHi));
        }
        if (Build.VERSION.SDK_INT >= 30 && zoom > 0.0f) {
            builder.set(CaptureRequest.CONTROL_ZOOM_RATIO, zoom);
        }
        if (st.highSpeed) {
            final CameraConstrainedHighSpeedCaptureSession hsSession =
                    (CameraConstrainedHighSpeedCaptureSession) session;
            final List<CaptureRequest> burst = hsSession.createHighSpeedRequestList(builder.build());
            synchronized (st.lock) {
                if (st.closed || st.session != session) {
                    return;
                }
            }
            hsSession.setRepeatingBurst(burst, null, handler);
        } else {
            final CaptureRequest req = builder.build();
            synchronized (st.lock) {
                if (st.closed || st.session != session) {
                    return;
                }
            }
            session.setRepeatingRequest(req, null, handler);
        }
    }

    /**
     * Updates CONTROL_ZOOM_RATIO live on a running session without restarting capture.
     */
    public static void setZoomRatio(long sessionId, float zoomRatio) {
        if (sessionId <= 0 || zoomRatio <= 0.0f) {
            return;
        }
        final SessionState st = SESSIONS.get(sessionId);
        if (st == null) {
            return;
        }
        final CameraCaptureSession sess;
        final CameraDevice dev;
        final Surface surf;
        synchronized (st.lock) {
            if (st.closed) {
                return;
            }
            st.zoomRatio = zoomRatio;
            sess = st.session;
            dev = st.device;
            surf = st.surface;
        }
        if (sess != null && dev != null && surf != null && surf.isValid()) {
            final Handler handler = ensureHandler();
            handler.post(() -> {
                try {
                    submitRepeating(st, sess, dev, surf, handler);
                } catch (Throwable t) {
                    Log.w(TAG, "session#" + st.id + " setZoomRatio(" + zoomRatio + ") failed: " + t.getMessage());
                }
            });
        }
    }

    /**
     * Stops only the session identified by {@code sessionId}.
     * Initiates device shutdown before native code deletes the reader. The camera Handler
     * keeps the ownership slot until onClosed(), so a successor cannot open it early.
     */
    public static void stop(long sessionId, String reason) {
        if (sessionId <= 0) {
            return;
        }
        final SessionState st = SESSIONS.remove(sessionId);
        if (st == null) {
            return;
        }

        final CameraCaptureSession sess;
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
        ensureHandler().post(() -> {
            PENDING.remove(st.cameraId, st);
            WAITING_CONFLICT.remove(st);
        });
        Log.i(TAG, "session#" + sessionId + " capture stopped (" + (reason != null ? reason : "") + ")");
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
