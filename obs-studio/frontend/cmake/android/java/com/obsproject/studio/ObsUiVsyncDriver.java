/* SPDX-License-Identifier: GPL-2.0-or-later */
package com.obsproject.studio;

import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.view.Choreographer;

import java.util.Locale;

/**
 * On-demand Android UI Choreographer bridge driving Qt's QAnimationDriver.
 * Arms callbacks only while Qt animations or QScroller are active, pauses in background,
 * and emits zero callbacks while idle.
 */
public final class ObsUiVsyncDriver {
    private static final String LOG_TAG = "OBS-ui-vsync";
    private static final Handler ui = new Handler(Looper.getMainLooper());

    interface VsyncSink {
        void onVsync(long token, long generation, long frameTimeNanos);
    }

    // Package-private test hook; null in production (calls nativeOnVsync directly).
    static VsyncSink testSink;

    private static native void nativeOnVsync(long token, long generation, long frameTimeNanos);

    private final long token;
    private boolean running;
    private boolean closed;
    private long activeGeneration;
    private Choreographer choreographer;
    private long sessionTicks;
    private long dupFrames;
    private long sessionStartNs;
    private long lastFrameNs;
    private long minDeltaNs = Long.MAX_VALUE;
    private long maxDeltaNs;

    private final Choreographer.FrameCallback frameCallback = new Choreographer.FrameCallback() {
        @Override
        public void doFrame(long frameTimeNanos) {
            if (closed || !running)
                return;
            if (lastFrameNs > 0 && frameTimeNanos <= lastFrameNs) {
                dupFrames++;
                if (!closed && running && choreographer != null)
                    choreographer.postFrameCallback(this);
                return;
            }
            final long generation = activeGeneration;
            recordTickOnUi(frameTimeNanos);
            final VsyncSink sink = testSink;
            if (sink != null) {
                sink.onVsync(token, generation, frameTimeNanos);
            } else {
                nativeOnVsync(token, generation, frameTimeNanos);
            }
            if (!closed && running && choreographer != null)
                choreographer.postFrameCallback(this);
        }
    };

    public ObsUiVsyncDriver(long token) {
        this.token = token;
    }

    private void resetSessionStatsOnUi() {
        sessionTicks = 0;
        dupFrames = 0;
        sessionStartNs = 0;
        lastFrameNs = 0;
        minDeltaNs = Long.MAX_VALUE;
        maxDeltaNs = 0;
    }

    private void recordTickOnUi(long frameTimeNanos) {
        if (sessionTicks == 0) {
            sessionStartNs = frameTimeNanos;
            minDeltaNs = Long.MAX_VALUE;
            maxDeltaNs = 0;
        } else if (lastFrameNs > 0 && frameTimeNanos > lastFrameNs) {
            final long delta = frameTimeNanos - lastFrameNs;
            if (delta < minDeltaNs)
                minDeltaNs = delta;
            if (delta > maxDeltaNs)
                maxDeltaNs = delta;
        }
        lastFrameNs = frameTimeNanos;
        sessionTicks++;
    }

    private void flushDiagOnUi(String reason) {
        if ((sessionTicks > 0 || dupFrames > 0)
                && "1".equals(ObsDisplayHost.readSystemProperty("debug.obs.display_stats"))) {
            final long elapsedNs = lastFrameNs > sessionStartNs ? (lastFrameNs - sessionStartNs) : 0;
            final double avgMs = sessionTicks > 1 ? (elapsedNs / (double) (sessionTicks - 1)) / 1e6 : 0.0;
            final double fps = avgMs > 0.0 ? 1000.0 / avgMs : 0.0;
            final double minMs = minDeltaNs < Long.MAX_VALUE ? minDeltaNs / 1e6 : 0.0;
            final double maxMs = maxDeltaNs / 1e6;
            Log.i(LOG_TAG, String.format(Locale.US,
                    "UI VSync %s: gen=%d ticks=%d dup=%d fps=%.1f delta_ms[min=%.2f avg=%.2f max=%.2f]",
                    reason, activeGeneration, sessionTicks, dupFrames, fps, minMs, avgMs, maxMs));
        }
        resetSessionStatsOnUi();
    }

    private void startOnUi(long generation) {
        if (closed)
            return;
        if (generation != 0 && generation < activeGeneration)
            return;
        if (running && generation != 0 && generation == activeGeneration)
            return;
        if (choreographer == null)
            choreographer = Choreographer.getInstance();
        if (running)
            flushDiagOnUi("restart");
        activeGeneration = generation;
        running = true;
        resetSessionStatsOnUi();
        choreographer.removeFrameCallback(frameCallback);
        choreographer.postFrameCallback(frameCallback);
    }

    private void stopOnUi(long generation) {
        if (generation != 0 && generation < activeGeneration)
            return;
        if (generation > activeGeneration)
            activeGeneration = generation;
        if (!running) {
            if (choreographer != null)
                choreographer.removeFrameCallback(frameCallback);
            return;
        }
        running = false;
        if (choreographer != null)
            choreographer.removeFrameCallback(frameCallback);
        flushDiagOnUi("stop");
    }

    public void start() {
        ui.post(() -> startOnUi(activeGeneration + 1));
    }

    public void start(final long generation) {
        ui.post(() -> startOnUi(generation));
    }

    public void stop() {
        ui.post(() -> stopOnUi(0));
    }

    public void stop(final long generation) {
        ui.post(() -> stopOnUi(generation));
    }

    public void close() {
        ui.post(() -> {
            closed = true;
            if (running) {
                running = false;
                if (choreographer != null)
                    choreographer.removeFrameCallback(frameCallback);
                flushDiagOnUi("close");
            } else if (choreographer != null) {
                choreographer.removeFrameCallback(frameCallback);
            }
            choreographer = null;
        });
    }
}
