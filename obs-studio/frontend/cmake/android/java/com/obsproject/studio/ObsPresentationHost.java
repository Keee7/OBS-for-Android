/* SPDX-License-Identifier: GPL-2.0-or-later */
package com.obsproject.studio;

import android.app.Presentation;
import android.content.Context;
import android.graphics.Color;
import android.graphics.Rect;
import android.graphics.SurfaceTexture;
import android.hardware.display.DisplayManager;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.view.Display;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.TextureView;
import android.view.View;
import android.view.ViewGroup;
import android.widget.FrameLayout;

import java.util.ArrayDeque;
import java.util.ArrayList;

/** Hosts an OBS Projector / Multiview render target on an Android external Presentation display. */
public final class ObsPresentationHost implements TextureView.SurfaceTextureListener, SurfaceHolder.Callback {
    private static final String TAG = "OBS-presentation";
    private static final Handler ui = new Handler(Looper.getMainLooper());
    /** Bounded wait for the Qt/OBS side to destroy the EGL swapchain in surfaceDestroyed(). */
    private static final long SURFACE_DESTROY_WAIT_NS = 1_000_000_000L;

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

    private final Context activityContext;
    private final int displayId;
    private final long id;
    private final ArrayDeque<Retired> retired = new ArrayDeque<>();
    private Presentation presentation;
    private View view;
    private SurfaceView surfaceView;
    private Surface surface;
    private boolean surfaceOwned;
    private int surfaceWidth;
    private int surfaceHeight;
    private String backendName = "SurfaceView";
    private int generation;
    private int releasedGeneration;
    private boolean closed;

    private static native void nativeSurfaceChanged(long id, Surface surface, int width, int height, int generation);
    private static native void nativeDisplayDismissed(long id);

    /** Return connected external Presentation displays as "displayId|name|width|height". */
    public static String[] listExternalDisplays(Context context) {
        if (context == null)
            return new String[0];
        DisplayManager dm = (DisplayManager) context.getSystemService(Context.DISPLAY_SERVICE);
        if (dm == null)
            return new String[0];

        Display[] displays = dm.getDisplays(DisplayManager.DISPLAY_CATEGORY_PRESENTATION);
        if (displays == null || displays.length == 0)
            return new String[0];

        ArrayList<String> out = new ArrayList<>();
        for (Display d : displays) {
            if (d == null || d.getDisplayId() == Display.DEFAULT_DISPLAY)
                continue;
            int w = 0;
            int h = 0;
            try {
                Display.Mode mode = d.getMode();
                if (mode != null) {
                    w = mode.getPhysicalWidth();
                    h = mode.getPhysicalHeight();
                }
            } catch (Exception ignored) {
            }
            if (w <= 0 || h <= 0) {
                w = 1920;
                h = 1080;
            }
            String name = d.getName();
            if (name == null || name.trim().isEmpty()) {
                name = "External Display " + d.getDisplayId();
            } else {
                name = name.replace('|', ' ').trim();
            }
            out.add(d.getDisplayId() + "|" + name + "|" + w + "|" + h);
        }
        return out.toArray(new String[0]);
    }

    public ObsPresentationHost(Context activityContext, int displayId, long id) {
        this.activityContext = activityContext;
        this.displayId = displayId;
        this.id = id;
        ui.post(this::mount);
    }

    private synchronized void mount() {
        if (closed || activityContext == null)
            return;

        DisplayManager dm = (DisplayManager) activityContext.getSystemService(Context.DISPLAY_SERVICE);
        Display target = dm != null ? dm.getDisplay(displayId) : null;
        if (target == null) {
            Log.w(TAG, "External display " + displayId + " not found");
            nativeDisplayDismissed(id);
            return;
        }

        final boolean useSurfaceView = !"0".equals(
                ObsDisplayHost.readSystemProperty("debug.obs.presentation.surface_view").trim());
        try {
            presentation = new Presentation(activityContext, target) {
                @Override
                protected void onCreate(Bundle savedInstanceState) {
                    super.onCreate(savedInstanceState);
                    FrameLayout root = new FrameLayout(getContext());
                    root.setBackgroundColor(Color.BLACK);
                    if (useSurfaceView) {
                        SurfaceView sv = new SurfaceView(getContext());
                        sv.setFocusable(false);
                        sv.setClickable(false);
                        sv.setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_NO);
                        sv.setZOrderOnTop(false);
                        sv.setZOrderMediaOverlay(false);
                        sv.getHolder().addCallback(ObsPresentationHost.this);
                        root.addView(sv, new FrameLayout.LayoutParams(
                                ViewGroup.LayoutParams.MATCH_PARENT,
                                ViewGroup.LayoutParams.MATCH_PARENT));
                        synchronized (ObsPresentationHost.this) {
                            surfaceView = sv;
                            view = sv;
                            backendName = "SurfaceView";
                        }
                        setContentView(root);
                        attachSurfaceViewSurface(sv.getHolder(), sv.getWidth(), sv.getHeight());
                    } else {
                        TextureView tv = new TextureView(getContext());
                        tv.setFocusable(false);
                        tv.setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_NO);
                        tv.setSurfaceTextureListener(ObsPresentationHost.this);
                        root.addView(tv, new FrameLayout.LayoutParams(
                                ViewGroup.LayoutParams.MATCH_PARENT,
                                ViewGroup.LayoutParams.MATCH_PARENT));
                        synchronized (ObsPresentationHost.this) {
                            surfaceView = null;
                            view = tv;
                            backendName = "TextureView";
                        }
                        setContentView(root);
                    }
                }

                @Override
                protected void onStop() {
                    super.onStop();
                    boolean notify;
                    synchronized (ObsPresentationHost.this) {
                        notify = !closed;
                    }
                    if (notify) {
                        nativeDisplayDismissed(id);
                    }
                }
            };
            presentation.show();
            Log.i(TAG, "Presentation shown on external display " + displayId + " (backend=" + backendName + ")");
        } catch (Exception e) {
            Log.e(TAG, "Failed to show Presentation on display " + displayId, e);
            presentation = null;
            nativeDisplayDismissed(id);
        }
    }

    private synchronized void attachSurfaceViewSurface(final SurfaceHolder holder, int width, int height) {
        if (closed || holder == null)
            return;
        final Surface next = holder.getSurface();
        if (next == null || !next.isValid())
            return;
        if (width <= 0 || height <= 0) {
            final Rect frame = holder.getSurfaceFrame();
            if (frame != null) {
                width = frame.width();
                height = frame.height();
            }
        }
        if (surface == next) {
            if (width > 0 && height > 0 && (width != surfaceWidth || height != surfaceHeight)) {
                surfaceWidth = width;
                surfaceHeight = height;
                nativeSurfaceChanged(id, next, width, height, generation);
            }
            return;
        }
        // Borrowed from SurfaceHolder; Android owns this Surface and we must never release() it.
        surface = next;
        surfaceOwned = false;
        surfaceWidth = Math.max(width, 0);
        surfaceHeight = Math.max(height, 0);
        nativeSurfaceChanged(id, next, surfaceWidth, surfaceHeight, ++generation);
    }

    @Override
    public void surfaceCreated(SurfaceHolder holder) {
        attachSurfaceViewSurface(holder, 0, 0);
    }

    @Override
    public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
        attachSurfaceViewSurface(holder, width, height);
    }

    @Override
    public synchronized void surfaceDestroyed(SurfaceHolder holder) {
        final Surface old = surface;
        surface = null;
        surfaceOwned = false;
        surfaceWidth = 0;
        surfaceHeight = 0;
        if (old == null || closed)
            return;

        // Never call release() on the SurfaceHolder's Surface: Android owns it.
        // Notify native to destroy/detach the EGLSurface, then wait (bounded)
        // until OBS has detached it before returning to the framework.
        final int gen = ++generation;
        nativeSurfaceChanged(id, null, 0, 0, gen);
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
            Log.w(TAG, "surfaceDestroyed timed out waiting for EGL detach (id=" + id
                    + " displayId=" + displayId + " gen=" + gen + ")");
        }
    }

    @Override
    public synchronized void onSurfaceTextureAvailable(SurfaceTexture texture, int width, int height) {
        if (closed)
            return;
        surface = new Surface(texture);
        surfaceOwned = true;
        surfaceWidth = Math.max(width, 0);
        surfaceHeight = Math.max(height, 0);
        nativeSurfaceChanged(id, surface, surfaceWidth, surfaceHeight, ++generation);
    }

    @Override
    public synchronized void onSurfaceTextureSizeChanged(SurfaceTexture texture, int width, int height) {
        if (closed || surface == null)
            return;
        surfaceWidth = Math.max(width, 0);
        surfaceHeight = Math.max(height, 0);
        nativeSurfaceChanged(id, surface, surfaceWidth, surfaceHeight, generation);
    }

    @Override
    public synchronized boolean onSurfaceTextureDestroyed(SurfaceTexture texture) {
        if (surface == null)
            return true;

        Surface old = surface;
        surface = null;
        surfaceOwned = false;
        surfaceWidth = 0;
        surfaceHeight = 0;
        if (closed) {
            old.release();
            return true;
        }

        retired.add(new Retired(++generation, old, texture));
        nativeSurfaceChanged(id, null, 0, 0, generation);
        return false;
    }

    @Override
    public void onSurfaceTextureUpdated(SurfaceTexture texture) {}

    public synchronized void releaseRetired(int throughGeneration) {
        while (!retired.isEmpty() && retired.peek().generation <= throughGeneration)
            retired.remove().release();
        if (throughGeneration > releasedGeneration)
            releasedGeneration = throughGeneration;
        notifyAll();
    }

    public synchronized void close() {
        closed = true;
        if (surfaceOwned && surface != null)
            surface.release();
        surface = null;
        surfaceOwned = false;
        surfaceWidth = 0;
        surfaceHeight = 0;
        releaseRetired(Integer.MAX_VALUE);
        final Presentation p = presentation;
        final SurfaceView sv = surfaceView;
        presentation = null;
        surfaceView = null;
        view = null;
        ui.post(() -> {
            if (sv != null) {
                try {
                    final SurfaceHolder holder = sv.getHolder();
                    if (holder != null)
                        holder.removeCallback(ObsPresentationHost.this);
                } catch (Exception ignored) {
                }
            }
            if (p != null) {
                try {
                    if (p.isShowing())
                        p.dismiss();
                } catch (Exception ignored) {
                }
            }
        });
    }
}
