/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "OBSAndroidVSyncAnimationDriver.hpp"
#include "OBSAndroidUpdateCoalescer.hpp"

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
std::atomic<OBSAndroidVSyncAnimationDriver *> g_activeDriver{nullptr};

void nativeOnVsync(JNIEnv *, jclass, jlong token, jlong generation, jlong frameTimeNanos)
{
	std::lock_guard lock(g_driversMutex);
	const auto it = g_drivers.find(static_cast<qint64>(token));
	if (it == g_drivers.end() || !it->second)
		return;
	const quint64 gen = (generation > 0) ? static_cast<quint64>(generation) : 0ULL;
	it->second->notifyVsyncFromUiThread(gen, static_cast<qint64>(frameTimeNanos));
}

bool registerVsyncCallbacks()
{
	static const bool registered = [] {
		QJniEnvironment env;
		const bool ok = env.registerNativeMethods(
			uiVsyncDriverClass, {{"nativeOnVsync", "(JJJ)V", reinterpret_cast<void *>(nativeOnVsync)}});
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

OBSAndroidVSyncAnimationDriver *OBSAndroidVSyncAnimationDriver::activeDriver()
{
	return g_activeDriver.load(std::memory_order_acquire);
}

OBSAndroidVSyncAnimationDriver::OBSAndroidVSyncAnimationDriver(QObject *parent) : QAnimationDriver(parent) {}

OBSAndroidVSyncAnimationDriver::~OBSAndroidVSyncAnimationDriver()
{
	OBSAndroidVSyncAnimationDriver *expected = this;
	if (g_activeDriver.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel))
		OBSAndroidUpdateCoalescer::clearVsyncBackend();

	if (installed) {
		uninstall();
		installed = false;
	}
	{
		std::lock_guard lock(g_driversMutex);
		if (token != 0)
			g_drivers.erase(token);
	}
	controller.onShutdown();
	callJavaClose();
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
	const bool paused = (state == Qt::ApplicationSuspended || state == Qt::ApplicationHidden);
	controller.onBackgroundPausedChanged(paused);

	connect(this, &QAnimationDriver::started, this, &OBSAndroidVSyncAnimationDriver::onDriverStarted);
	connect(this, &QAnimationDriver::stopped, this, &OBSAndroidVSyncAnimationDriver::onDriverStopped);
	if (qGuiApp) {
		connect(qGuiApp, &QGuiApplication::applicationStateChanged, this,
			&OBSAndroidVSyncAnimationDriver::onApplicationStateChanged);
	}

	install();
	installed = true;
	g_activeDriver.store(this, std::memory_order_release);
	OBSAndroidUpdateCoalescer::setVsyncBackend(
		[](OBSAndroidUpdateCoalescer::VsyncCallback cb) -> uint64_t {
			if (auto *drv = OBSAndroidVSyncAnimationDriver::activeDriver())
				return drv->subscribeFrameTick(std::move(cb));
			return 0;
		},
		[](uint64_t id) {
			if (auto *drv = OBSAndroidVSyncAnimationDriver::activeDriver())
				drv->unsubscribeFrameTick(id);
		});
	if (isRunning())
		dispatchJavaCommand(controller.onAnimationStarted(monotonicTimeNs()));
	return true;
}

qint64 OBSAndroidVSyncAnimationDriver::elapsed() const
{
	if (!isRunning())
		return 0;
	return static_cast<qint64>(controller.elapsed(static_cast<int64_t>(QAnimationDriver::elapsed())));
}

void OBSAndroidVSyncAnimationDriver::notifyVsyncFromUiThread(quint64 generation, qint64 frameTimeNanos)
{
	if (!controller.enqueueFromUiThread(static_cast<uint64_t>(generation), static_cast<int64_t>(frameTimeNanos)))
		return;

	QCoreApplication *app = QCoreApplication::instance();
	if (!app || QCoreApplication::closingDown()) {
		controller.cancelPendingTick();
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

uint64_t OBSAndroidVSyncAnimationDriver::subscribeFrameTick(FrameCallback cb)
{
	const auto res = controller.subscribe(std::move(cb));
	dispatchJavaCommand(res.command);
	return res.id;
}

void OBSAndroidVSyncAnimationDriver::unsubscribeFrameTick(uint64_t subId)
{
	const auto cmd = controller.unsubscribe(subId);
	dispatchJavaCommand(cmd);
	if (cmd.command == obs_android_ui_vsync::ChoreographerCommand::Stop)
		flushQtStats("unsubscribe");
}

void OBSAndroidVSyncAnimationDriver::onVsyncTick()
{
	const int64_t nowNs = static_cast<int64_t>(monotonicTimeNs());
	const int64_t fallbackMs = isRunning() ? static_cast<int64_t>(QAnimationDriver::elapsed()) : 0;
	const auto tick = controller.processVsyncTick(nowNs, fallbackMs, QCoreApplication::closingDown());
	if (!tick.accepted)
		return;

	if (tick.shouldAdvanceAnimation && isRunning())
		advance();

	if (!QCoreApplication::closingDown())
		controller.dispatchSubscribers(tick.sampleNs);
}

void OBSAndroidVSyncAnimationDriver::flushQtStats(const char *reason)
{
	const auto stats = controller.takeStats();
	if ((stats.qtTicks > 0 || stats.staleGenTicks > 0 || stats.dupTicks > 0) && displayStatsPropEnabled()) {
		const int64_t elapsedNs =
			(stats.qtLastTickNs > stats.qtSessionStartNs) ? (stats.qtLastTickNs - stats.qtSessionStartNs) : 0;
		const double avgMs = (stats.qtTicks > 1)
					     ? (static_cast<double>(elapsedNs) / static_cast<double>(stats.qtTicks - 1)) / 1e6
					     : 0.0;
		const double fps = (avgMs > 0.0) ? (1000.0 / avgMs) : 0.0;
		const double minMs = (stats.qtMinDeltaNs < std::numeric_limits<int64_t>::max())
					     ? static_cast<double>(stats.qtMinDeltaNs) / 1e6
					     : 0.0;
		const double maxMs = static_cast<double>(stats.qtMaxDeltaNs) / 1e6;
		__android_log_print(
			ANDROID_LOG_INFO, "OBS-ui-vsync",
			"Qt advance %s: qt_ticks=%lld coalesced=%lld stale_gen=%lld dup=%lld fps=%.1f delta_ms[min=%.2f avg=%.2f max=%.2f]",
			reason, static_cast<long long>(stats.qtTicks), static_cast<long long>(stats.coalesced),
			static_cast<long long>(stats.staleGenTicks), static_cast<long long>(stats.dupTicks), fps,
			minMs, avgMs, maxMs);
	}
}

void OBSAndroidVSyncAnimationDriver::onDriverStarted()
{
	dispatchJavaCommand(controller.onAnimationStarted(static_cast<int64_t>(monotonicTimeNs())));
}

void OBSAndroidVSyncAnimationDriver::onDriverStopped()
{
	const auto cmd = controller.onAnimationStopped();
	dispatchJavaCommand(cmd);
	if (cmd.command == obs_android_ui_vsync::ChoreographerCommand::Stop)
		flushQtStats("stop");
}

void OBSAndroidVSyncAnimationDriver::onApplicationStateChanged(Qt::ApplicationState state)
{
	const bool paused = (state == Qt::ApplicationSuspended || state == Qt::ApplicationHidden);
	const auto cmd = controller.onBackgroundPausedChanged(paused);
	dispatchJavaCommand(cmd);
	if (cmd.command == obs_android_ui_vsync::ChoreographerCommand::Stop)
		flushQtStats("pause");
}

void OBSAndroidVSyncAnimationDriver::dispatchJavaCommand(const obs_android_ui_vsync::CommandResult &cmd)
{
	if (!javaDriver.isValid())
		return;
	switch (cmd.command) {
	case obs_android_ui_vsync::ChoreographerCommand::Start:
		javaDriver.callMethod<void>("start", "(J)V", static_cast<jlong>(cmd.generation));
		break;
	case obs_android_ui_vsync::ChoreographerCommand::Stop:
		javaDriver.callMethod<void>("stop", "(J)V", static_cast<jlong>(cmd.generation));
		break;
	case obs_android_ui_vsync::ChoreographerCommand::None:
		return;
	}
	QJniEnvironment env;
	env.checkAndClearExceptions();
}

void OBSAndroidVSyncAnimationDriver::callJavaClose()
{
	if (!javaDriver.isValid())
		return;
	javaDriver.callMethod<void>("close");
	QJniEnvironment env;
	env.checkAndClearExceptions();
}

#endif
