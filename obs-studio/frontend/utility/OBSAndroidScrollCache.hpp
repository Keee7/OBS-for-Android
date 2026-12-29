/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#ifdef __ANDROID__
class QAbstractScrollArea;
class QScrollArea;
class QScroller;

// Attaches an on-demand viewport-band tile cache to eligible QScrollArea forms so
// active QScroller drags/flings reuse cached bands and render only newly exposed strips,
// releasing 100% of cached tiles the instant scrolling stops.
void obsAndroidAttachScrollCache(QAbstractScrollArea *area, QScroller *scroller);

// Schedules a one-time, idle 1x1 QWidget::render() warmup on newly shown dialog QScrollAreas
// so Qt's QWidgetPrivate::prepareToRender() flushes pending geometry events across stacked
// dialog tabs before the user's first fling instead of stalling frame 0 by ~40-50ms.
void obsAndroidScheduleScrollCacheWarmup(QScrollArea *area);
#endif
