/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "OBSAndroidVSyncAnimationDriver.hpp"

#ifdef __ANDROID__

#include <QApplication>
#include <QCoreApplication>
#include <QGuiApplication>
#include <QJniEnvironment>
#include <QMetaObject>

#include <android/log.h>
#include <sys/system_properties.h>
#include <time.h>

#include <limits>
#include <mutex>
#include <unordered_map>

#include "moc_OBSAndroidVSyncAnimationDriver.cpp"

namespace {
constexpr char uiVsyncDriverClass[] = "com/obsproject/studio/ObsUiVsyncDriver";

qint64 monotonicTimeNs()
{
	struct timespec ts = {};
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return static_cast<qint64>(ts.tv_sec) * 1000000000LL + static_cast<qint64>(ts.tv_nsec);
}

bool displayStatsPropEnabled()
{
	char val[PROP_VALUE_MAX] = {0};
	return __system_property_get("debug.obs.display_stats", val) > 0 && val[0] == '1' && val[1] == '\0';
}

std::mutex g_driversMutex;
std::unordered_map<qint64, OBSAndroidVSyncAnimationDriver *> g_drivers;
qint64 g_nextToken = 0;

void nativeOnVsync(JNIEnv *, jclass, jlong token, jlong frameTimeNanos)
{
	std::lock_guard lock(g_driversMutex);
	const auto it = g_drivers.find(static_cast<qint64>(token));
	if (it == g_drivers.end() || !it->second)
		return;
	it->second->notifyVsyncFromUiThread(static_cast<qint64>(frameTimeNanos));
}

bool registerVsyncCallbacks()
{
	static const bool registered = [] {
		QJniEnvironment env;
		const bool ok = env.registerNativeMethods(
			uiVsyncDriverClass, {{"nativeOnVsync", "(JJ)V", reinterpret_cast<void *>(nativeOnVsync)}});
		env.checkAndClearExceptions();
		return ok;
	}();
	return registered;
}
} // namespace

OBSAndroidVSyncAnimationDriver *OBSAndroidVSyncAnimationDriver::installForApplication(QApplication *app)
{
	if (!app)
		return nullptr;

	auto *driver = new OBSAndroidVSyncAnimationDriver(app);
	if (!driver->initialize()) {
		delete driver;
		return nullptr;
	}
	return driver;
}

OBSAndroidVSyncAnimationDriver::OBSAndroidVSyncAnimationDriver(QObject *parent) : QAnimationDriver(parent) {}

OBSAndroidVSyncAnimationDriver::~OBSAndroidVSyncAnimationDriver()
{
	if (installed) {
		uninstall();
		installed = false;
	}
	{
		std::lock_guard lock(g_driversMutex);
		if (token != 0)
			g_drivers.erase(token);
	}
	tickPending.store(false, std::memory_order_release);
	callJavaMethod("close");
	javaDriver = QJniObject();
}

bool OBSAndroidVSyncAnimationDriver::initialize()
{
	if (!registerVsyncCallbacks())
		return false;

	{
		std::lock_guard lock(g_driversMutex);
		token = ++g_nextToken;
		g_drivers.emplace(token, this);
	}

	javaDriver = QJniObject(uiVsyncDriverClass, "(J)V", static_cast<jlong>(token));
	QJniEnvironment env;
	if (env.checkAndClearExceptions() || !javaDriver.isValid()) {
		std::lock_guard lock(g_driversMutex);
		g_drivers.erase(token);
		token = 0;
		javaDriver = QJniObject();
		return false;
	}

	const auto state = QGuiApplication::applicationState();
	backgroundPaused = (state == Qt::ApplicationSuspended || state == Qt::ApplicationHidden);

	connect(this, &QAnimationDriver::started, this, &OBSAndroidVSyncAnimationDriver::onDriverStarted);
	connect(this, &QAnimationDriver::stopped, this, &OBSAndroidVSyncAnimationDriver::onDriverStopped);
	if (qGuiApp) {
		connect(qGuiApp, &QGuiApplication::applicationStateChanged, this,
			&OBSAndroidVSyncAnimationDriver::onApplicationStateChanged);
	}

	install();
	installed = true;
	if (isRunning() && !backgroundPaused)
		callJavaMethod("start");
	return true;
}

qint64 OBSAndroidVSyncAnimationDriver::elapsed() const
{
	if (!isRunning())
		return 0;
	if (hasVsyncTick)
		return lastElapsedMs;
	return QAnimationDriver::elapsed();
}

void OBSAndroidVSyncAnimationDriver::notifyVsyncFromUiThread(qint64 frameTimeNanos)
{
	latestFrameTimeNs.store(frameTimeNanos, std::memory_order_release);
	// Coalesce pending VSync ticks so a busy Qt GUI thread never accumulates a backlog.
	if (tickPending.exchange(true, std::memory_order_acq_rel)) {
		coalescedTicks.fetch_add(1, std::memory_order_relaxed);
		return;
	}

	QCoreApplication *app = QCoreApplication::instance();
	if (!app || QCoreApplication::closingDown()) {
		tickPending.store(false, std::memory_order_release);
		return;
	}

	const qint64 tok = token;
	QMetaObject::invokeMethod(
		app,
		[tok]() {
			OBSAndroidVSyncAnimationDriver *driver = nullptr;
			{
				std::lock_guard lock(g_driversMutex);
				const auto it = g_drivers.find(tok);
				if (it == g_drivers.end())
					return;
				driver = it->second;
			}
			if (driver)
				driver->onVsyncTick();
		},
		Qt::QueuedConnection);
}

void OBSAndroidVSyncAnimationDriver::onVsyncTick()
{
	tickPending.store(false, std::memory_order_release);
	if (!isRunning() || backgroundPaused || QCoreApplication::closingDown())
		return;

	const qint64 ftNs = latestFrameTimeNs.load(std::memory_order_acquire);
	const qint64 nowNs = monotonicTimeNs();
	const qint64 sampleNs = (ftNs > 0) ? ftNs : nowNs;

	if (startClockNs == 0)
		startClockNs = sampleNs;
	const qint64 vsyncMs = (sampleNs > startClockNs) ? ((sampleNs - startClockNs) / 1000000LL) : 0;
	if (!hasVsyncTick) {
		const qint64 baseMs = QAnimationDriver::elapsed();
		lastElapsedMs = (vsyncMs >= baseMs) ? vsyncMs : baseMs;
		hasVsyncTick = true;
	} else if (vsyncMs > lastElapsedMs) {
		lastElapsedMs = vsyncMs;
	}

	if (qtSessionTicks == 0) {
		qtSessionStartNs = nowNs;
		qtMinDeltaNs = std::numeric_limits<qint64>::max();
		qtMaxDeltaNs = 0;
	} else if (nowNs > qtLastTickNs) {
		const qint64 delta = nowNs - qtLastTickNs;
		if (delta < qtMinDeltaNs)
			qtMinDeltaNs = delta;
		if (delta > qtMaxDeltaNs)
			qtMaxDeltaNs = delta;
	}
	qtLastTickNs = nowNs;
	qtSessionTicks++;

	advance();
}

void OBSAndroidVSyncAnimationDriver::flushQtStats(const char *reason)
{
	const qint64 ticks = qtSessionTicks;
	const qint64 coalesced = coalescedTicks.exchange(0, std::memory_order_relaxed);
	if (ticks > 0 && displayStatsPropEnabled()) {
		const qint64 elapsedNs = (qtLastTickNs > qtSessionStartNs) ? (qtLastTickNs - qtSessionStartNs) : 0;
		const double avgMs = (ticks > 1) ? (static_cast<double>(elapsedNs) / static_cast<double>(ticks - 1)) / 1e6
						 : 0.0;
		const double fps = (avgMs > 0.0) ? (1000.0 / avgMs) : 0.0;
		const double minMs = (qtMinDeltaNs < std::numeric_limits<qint64>::max())
					     ? static_cast<double>(qtMinDeltaNs) / 1e6
					     : 0.0;
		const double maxMs = static_cast<double>(qtMaxDeltaNs) / 1e6;
		__android_log_print(ANDROID_LOG_INFO, "OBS-ui-vsync",
				    "Qt advance %s: qt_ticks=%lld coalesced=%lld fps=%.1f delta_ms[min=%.2f avg=%.2f max=%.2f]",
				    reason, static_cast<long long>(ticks), static_cast<long long>(coalesced), fps,
				    minMs, avgMs, maxMs);
	}
	qtSessionTicks = 0;
	qtSessionStartNs = 0;
	qtLastTickNs = 0;
	qtMinDeltaNs = 0;
	qtMaxDeltaNs = 0;
}

void OBSAndroidVSyncAnimationDriver::onDriverStarted()
{
	tickPending.store(false, std::memory_order_release);
	coalescedTicks.store(0, std::memory_order_relaxed);
	hasVsyncTick = false;
	startClockNs = monotonicTimeNs();
	lastElapsedMs = 0;
	qtSessionTicks = 0;
	qtSessionStartNs = 0;
	qtLastTickNs = 0;
	if (!backgroundPaused)
		callJavaMethod("start");
}

void OBSAndroidVSyncAnimationDriver::onDriverStopped()
{
	tickPending.store(false, std::memory_order_release);
	hasVsyncTick = false;
	callJavaMethod("stop");
	flushQtStats("stop");
}

void OBSAndroidVSyncAnimationDriver::onApplicationStateChanged(Qt::ApplicationState state)
{
	const bool paused = (state == Qt::ApplicationSuspended || state == Qt::ApplicationHidden);
	if (paused == backgroundPaused)
		return;
	backgroundPaused = paused;
	if (paused) {
		tickPending.store(false, std::memory_order_release);
		callJavaMethod("stop");
		flushQtStats("pause");
	} else if (isRunning()) {
		callJavaMethod("start");
	}
}

void OBSAndroidVSyncAnimationDriver::callJavaMethod(const char *name)
{
	if (!javaDriver.isValid())
		return;
	javaDriver.callMethod<void>(name);
	QJniEnvironment env;
	env.checkAndClearExceptions();
}

#endif
