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

    private static native void nativeOnVsync(long token, long frameTimeNanos);

    private final long token;
    private boolean running;
    private boolean closed;
    private Choreographer choreographer;
    private long sessionTicks;
    private long sessionStartNs;
    private long lastFrameNs;
    private long minDeltaNs = Long.MAX_VALUE;
    private long maxDeltaNs;

    private final Choreographer.FrameCallback frameCallback = new Choreographer.FrameCallback() {
        @Override
        public void doFrame(long frameTimeNanos) {
            if (closed || !running)
                return;
            recordTickOnUi(frameTimeNanos);
            nativeOnVsync(token, frameTimeNanos);
            if (!closed && running && choreographer != null)
                choreographer.postFrameCallback(this);
        }
    };

    public ObsUiVsyncDriver(long token) {
        this.token = token;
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
        if (sessionTicks > 0 && "1".equals(ObsDisplayHost.readSystemProperty("debug.obs.display_stats"))) {
            final long elapsedNs = lastFrameNs > sessionStartNs ? (lastFrameNs - sessionStartNs) : 0;
            final double avgMs = sessionTicks > 1 ? (elapsedNs / (double) (sessionTicks - 1)) / 1e6 : 0.0;
            final double fps = avgMs > 0.0 ? 1000.0 / avgMs : 0.0;
            final double minMs = minDeltaNs < Long.MAX_VALUE ? minDeltaNs / 1e6 : 0.0;
            final double maxMs = maxDeltaNs / 1e6;
            Log.i(LOG_TAG, String.format(Locale.US,
                    "UI VSync %s: ticks=%d fps=%.1f delta_ms[min=%.2f avg=%.2f max=%.2f]",
                    reason, sessionTicks, fps, minMs, avgMs, maxMs));
        }
        sessionTicks = 0;
        sessionStartNs = 0;
        lastFrameNs = 0;
        minDeltaNs = Long.MAX_VALUE;
        maxDeltaNs = 0;
    }

    public void start() {
        ui.post(() -> {
            if (closed || running)
                return;
            if (choreographer == null)
                choreographer = Choreographer.getInstance();
            running = true;
            sessionTicks = 0;
            sessionStartNs = 0;
            lastFrameNs = 0;
            minDeltaNs = Long.MAX_VALUE;
            maxDeltaNs = 0;
            choreographer.removeFrameCallback(frameCallback);
            choreographer.postFrameCallback(frameCallback);
        });
    }

    public void stop() {
        ui.post(() -> {
            if (!running)
                return;
            running = false;
            if (choreographer != null)
                choreographer.removeFrameCallback(frameCallback);
            flushDiagOnUi("stop");
        });
    }

    public void close() {
        ui.post(() -> {
            closed = true;
            if (running) {
                running = false;
                if (choreographer != null)
                    choreographer.removeFrameCallback(frameCallback);
                flushDiagOnUi("close");
            }
            choreographer = null;
        });
    }
}
