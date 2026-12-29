/* SPDX-License-Identifier: GPL-2.0-or-later */
/******************************************************************************
    Copyright (C) 2026 OBS for Android Contributors

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <http://www.gnu.org/licenses/>.
******************************************************************************/

#include "OBSAndroidUiProfiler.hpp"

#ifdef __ANDROID__

#include <QByteArray>
#include <QCoreApplication>
#include <QEvent>
#include <QMetaObject>
#include <QObject>
#include <QPaintEvent>
#include <QRect>
#include <QRegion>
#include <QString>
#include <QThread>

#include <android/log.h>
#include <sys/system_properties.h>
#include <time.h>

namespace {

using namespace obs_android_ui_profiler;

constexpr const char *kLogTag = "OBS-ui-prof";

ToggleState g_toggle;
std::atomic<bool> g_wasEnabledOnGuiThread{false};

ProfilerEngine &guiEngine()
{
	static ProfilerEngine engine;
	return engine;
}

int64_t monotonicTimeNs() noexcept
{
	struct timespec ts = {};
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + static_cast<int64_t>(ts.tv_nsec);
}

bool displayStatsPropEnabled() noexcept
{
	char val[PROP_VALUE_MAX] = {0};
	return __system_property_get("debug.obs.display_stats", val) > 0 && val[0] == '1' && val[1] == '\0';
}

bool isGuiThread() noexcept
{
	QCoreApplication *app = QCoreApplication::instance();
	return app && QThread::currentThread() == app->thread();
}

void logSummary(const WindowSummary &summary) noexcept
{
	const auto lines = ProfilerEngine::formatReport(summary);
	for (const auto &line : lines) {
		__android_log_print(ANDROID_LOG_INFO, kLogTag, "%s", line.c_str());
	}
}

EventCategory classifyEvent(QEvent::Type type) noexcept
{
	switch (type) {
	case QEvent::Paint:
		return EventCategory::Paint;
	case QEvent::UpdateRequest:
		return EventCategory::UpdateRequest;
	case QEvent::LayoutRequest:
		return EventCategory::LayoutRequest;
	case QEvent::StyleChange:
	case QEvent::Polish:
	case QEvent::PolishRequest:
		return EventCategory::StylePolish;
	default:
		return EventCategory::Other;
	}
}

const char *eventTypeName(QEvent::Type type) noexcept
{
	switch (type) {
	case QEvent::Paint:
		return "Paint";
	case QEvent::UpdateRequest:
		return "UpdateRequest";
	case QEvent::LayoutRequest:
		return "LayoutRequest";
	case QEvent::StyleChange:
		return "StyleChange";
	case QEvent::Polish:
		return "Polish";
	case QEvent::PolishRequest:
		return "PolishRequest";
	case QEvent::Timer:
		return "Timer";
	case QEvent::MetaCall:
		return "MetaCall";
	case QEvent::Show:
		return "Show";
	case QEvent::Hide:
		return "Hide";
	case QEvent::Resize:
		return "Resize";
	case QEvent::Move:
		return "Move";
	case QEvent::MouseButtonPress:
		return "MousePress";
	case QEvent::MouseButtonRelease:
		return "MouseRelease";
	case QEvent::MouseMove:
		return "MouseMove";
	case QEvent::TouchBegin:
		return "TouchBegin";
	case QEvent::TouchUpdate:
		return "TouchUpdate";
	case QEvent::TouchEnd:
		return "TouchEnd";
	case QEvent::TouchCancel:
		return "TouchCancel";
	case QEvent::KeyPress:
		return "KeyPress";
	case QEvent::KeyRelease:
		return "KeyRelease";
	case QEvent::DeferredDelete:
		return "DeferredDelete";
	case QEvent::InputMethod:
		return "InputMethod";
	case QEvent::WindowActivate:
		return "WindowActivate";
	case QEvent::WindowDeactivate:
		return "WindowDeactivate";
	case QEvent::FocusIn:
		return "FocusIn";
	case QEvent::FocusOut:
		return "FocusOut";
	case QEvent::ApplicationFontChange:
		return "AppFontChange";
	case QEvent::ApplicationPaletteChange:
		return "AppPaletteChange";
	case QEvent::Wheel:
		return "Wheel";
	case QEvent::ContextMenu:
		return "ContextMenu";
	case QEvent::Close:
		return "Close";
	default:
		return nullptr;
	}
}

// Extracts ClassName#objectName (or ClassName) into a fixed stack buffer
// BEFORE QApplication::notify() so receiver is never touched after notify().
void formatTargetLabel(const QObject *receiver, char *buf, size_t bufSize) noexcept
{
	if (!buf || bufSize == 0)
		return;

	if (!receiver) {
		std::snprintf(buf, bufSize, "<null>");
		return;
	}

	const QMetaObject *mo = receiver->metaObject();
	const char *cls = (mo && mo->className()) ? mo->className() : "<QObject>";
	const QString objName = receiver->objectName();
	if (objName.isEmpty()) {
		std::snprintf(buf, bufSize, "%s", cls);
		return;
	}

	const QByteArray utf8 = objName.toUtf8();
	std::snprintf(buf, bufSize, "%s#%.*s", cls, static_cast<int>(utf8.size()), utf8.constData());
}

} // namespace

OBSAndroidUiProfilerScope::OBSAndroidUiProfilerScope(QObject *receiver, QEvent *event) noexcept
{
	if (!event)
		return;

	const int64_t nowNs = monotonicTimeNs();
	const bool enabled = g_toggle.poll(nowNs, displayStatsPropEnabled);
	if (!enabled) {
		// If profiling was just turned off on the GUI thread, flush any pending window once.
		if (g_wasEnabledOnGuiThread.load(std::memory_order_relaxed) && isGuiThread()) {
			g_wasEnabledOnGuiThread.store(false, std::memory_order_relaxed);
			ProfilerEngine &engine = guiEngine();
			if (engine.nestingDepth() == 0) {
				WindowSummary summary;
				if (engine.flush(nowNs, "disable", &summary))
					logSummary(summary);
			}
		}
		return;
	}

	if (!isGuiThread())
		return;

	g_wasEnabledOnGuiThread.store(true, std::memory_order_relaxed);

	const QEvent::Type evType = event->type();
	const EventCategory category = classifyEvent(evType);

	uint64_t dirtyPixels = 0;
	uint64_t dirtyRects = 0;
	if (category == EventCategory::Paint) {
		const auto *paintEvent = static_cast<const QPaintEvent *>(event);
		const QRegion &region = paintEvent->region();
		const int rc = region.rectCount();
		dirtyRects = rc > 0 ? static_cast<uint64_t>(rc) : 0ULL;
		for (const QRect &r : region) {
			if (r.isValid()) {
				dirtyPixels +=
					static_cast<uint64_t>(r.width()) * static_cast<uint64_t>(r.height());
			}
		}
	}

	char labelBuf[128];
	formatTargetLabel(receiver, labelBuf, sizeof(labelBuf));

	guiEngine().beginEvent(nowNs, category, static_cast<int>(evType), eventTypeName(evType), labelBuf, dirtyPixels,
			       dirtyRects);
	active_ = true;
}

void OBSAndroidUiProfilerScope::finish() noexcept
{
	if (!active_)
		return;
	active_ = false;

	const int64_t endNs = monotonicTimeNs();
	WindowSummary summary;
	if (guiEngine().endEvent(endNs, &summary)) {
		logSummary(summary);
	}
}

void OBSAndroidUiProfilerFlush(const char *reason) noexcept
{
	if (!g_wasEnabledOnGuiThread.load(std::memory_order_relaxed) && !g_toggle.cachedEnabled())
		return;
	if (!isGuiThread())
		return;

	const int64_t nowNs = monotonicTimeNs();
	WindowSummary summary;
	if (guiEngine().flush(nowNs, reason ? reason : "flush", &summary)) {
		logSummary(summary);
	}
	g_wasEnabledOnGuiThread.store(false, std::memory_order_relaxed);
}

#endif
