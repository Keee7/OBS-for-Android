/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "OBSAndroidPluginStore.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <sstream>

#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#endif

#if defined(__ANDROID__) && !defined(OBS_ANDROID_PLUGIN_STORE_STANDALONE)
#include <QFile>
#include <QString>
#include <QStringList>
#include <util/base.h>
#endif

namespace OBSAndroidPlugin {

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

constexpr const char *kStageIdle = "idle";
constexpr const char *kStageLoading = "loading";
constexpr const char *kStagePostLoad = "post_load";
constexpr const char *kStageSceneInit = "scene_init";
constexpr const char *kStageHealthy = "healthy";

std::string stageToString(BootStage stage)
{
	switch (stage) {
	case BootStage::Loading:
		return kStageLoading;
	case BootStage::PostLoad:
		return kStagePostLoad;
	case BootStage::SceneInit:
		return kStageSceneInit;
	case BootStage::Healthy:
		return kStageHealthy;
	case BootStage::Idle:
	default:
		return kStageIdle;
	}
}

BootStage stageFromString(const std::string &s)
{
	if (s == kStageLoading)
		return BootStage::Loading;
	if (s == kStagePostLoad)
		return BootStage::PostLoad;
	if (s == kStageSceneInit)
		return BootStage::SceneInit;
	if (s == kStageHealthy)
		return BootStage::Healthy;
	return BootStage::Idle;
}

std::mutex g_reservedMutex;
bool g_reservedLoaded = false;
std::set<std::string> g_reservedModules;

std::mutex g_bootMutex;
bool g_bootActive = false;

void logInfo(const std::string &msg)
{
#if defined(__ANDROID__) && !defined(OBS_ANDROID_PLUGIN_STORE_STANDALONE)
	blog(LOG_INFO, "[android-plugins] %s", msg.c_str());
#else
	(void)msg;
#endif
}

void logWarn(const std::string &msg)
{
#if defined(__ANDROID__) && !defined(OBS_ANDROID_PLUGIN_STORE_STANDALONE)
	blog(LOG_WARNING, "[android-plugins] %s", msg.c_str());
#else
	(void)msg;
#endif
}

uint64_t nowEpochMillis()
{
	using namespace std::chrono;
	return static_cast<uint64_t>(duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());
}

void loadDefaultReservedModulesLocked()
{
	if (g_reservedLoaded)
		return;
	g_reservedLoaded = true;

	static constexpr const char *kStaticReserved[] = {
		"android-audio",      "android-browser",  "android-camera", "android-capture",
		"android-mediacodec", "android-ndi",      "android-screen", "frontend-tools",
		"image-source",       "nikon-source",     "obs-encode-sink", "obs-ffmpeg",
		"obs-filters",        "obs-libfdk",       "obs-outputs",    "obs-transitions",
		"obs-webrtc",         "obs-websocket",    "obs-x264",       "obslua",
		"rtmp-services",      "text-freetype2",
	};
	for (const char *name : kStaticReserved)
		g_reservedModules.insert(name);

#if defined(__ANDROID__) && !defined(OBS_ANDROID_PLUGIN_STORE_STANDALONE)
	QFile manifest(QStringLiteral("assets:/obs-plugins/MANIFEST"));
	if (manifest.open(QIODevice::ReadOnly)) {
		const QByteArray bytes = manifest.readAll();
		for (const QString &line : QString::fromLatin1(bytes).split('\n', Qt::SkipEmptyParts)) {
			const QString first = line.section(' ', 0, 0).trimmed();
			if (first.endsWith(QLatin1String(".so"))) {
				const QString mod = first.left(first.size() - 3);
				if (!mod.isEmpty())
					g_reservedModules.insert(mod.toStdString());
			}
		}
	}
#endif
}

} // namespace

Store::Store(fs::path rootDir) : rootDir_(std::move(rootDir)) {}

fs::path Store::defaultRootFromEnv()
{
	const char *root = std::getenv("OBS_ROOT_PATH");
	if (!root || !*root)
		return {};
	return fs::path(root) / "user-plugins";
}

bool Store::isValidModuleName(std::string_view name)
{
	if (name.empty() || name.size() > 64)
		return false;
	auto isAlphaNum = [](char c) {
		return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
	};
	if (!isAlphaNum(name.front()))
		return false;
	for (char c : name) {
		/* Disallow '.' because libobs process_found_module truncates at '.'. */
		if (!isAlphaNum(c) && c != '-' && c != '_')
			return false;
	}
	return true;
}

fs::path Store::revisionDir(const std::string &module, const std::string &revision) const
{
	return rootDir_ / "store" / module / revision;
}

fs::path Store::binaryDir(const std::string &module, const std::string &revision) const
{
	return revisionDir(module, revision) / "bin" / "arm64-v8a";
}

fs::path Store::binaryFile(const std::string &module, const std::string &revision) const
{
	return binaryDir(module, revision) / (module + ".so");
}

fs::path Store::dataDir(const std::string &module, const std::string &revision) const
{
	return revisionDir(module, revision) / "data";
}

fs::path Store::currentModuleLink(const std::string &module) const
{
	return rootDir_ / "current" / module;
}

fs::path Store::stableDataDir(const std::string &module, const std::string &revision) const
{
#ifndef _WIN32
	const fs::path link = currentModuleLink(module);
	std::error_code ec;
	if (fs::is_symlink(link, ec) && fs::is_directory(link / "data", ec))
		return link / "data";
#endif
	return dataDir(module, revision);
}

void Store::syncCurrentSymlinks(const PluginIndex &active) const
{
#ifndef _WIN32
	const fs::path curRoot = rootDir_ / "current";
	std::error_code ec;
	fs::create_directories(curRoot, ec);
	if (ec)
		return;

	/* Update/create stable symlinks for active modules: current/<mod> -> ../store/<mod>/<rev>. */
	for (const auto &[mod, rec] : active.plugins) {
		if (!isValidModuleName(mod) || rec.revision.empty())
			continue;
		const fs::path linkPath = curRoot / mod;
		const fs::path tmpLink = curRoot / (".tmp-" + mod);
		const fs::path relTarget = fs::path("..") / "store" / mod / rec.revision;
		fs::remove(tmpLink, ec);
		ec.clear();
		fs::create_directory_symlink(relTarget, tmpLink, ec);
		if (ec) {
			fs::remove(tmpLink, ec);
			continue;
		}
		fs::rename(tmpLink, linkPath, ec);
		if (ec)
			fs::remove(tmpLink, ec);
	}

	/* Remove stale symlinks for uninstalled modules. */
	for (const auto &entry : fs::directory_iterator(curRoot, ec)) {
		const std::string name = entry.path().filename().string();
		if (active.plugins.count(name) == 0) {
			std::error_code rmEc;
			fs::remove(entry.path(), rmEc);
		}
	}
#else
	(void)active;
#endif
}

bool Store::ensureLayout() const
{
	if (rootDir_.empty())
		return false;
	std::error_code ec;
	fs::create_directories(rootDir_ / "store", ec);
	return !ec;
}

bool Store::writeFileAtomic(const fs::path &target, const std::string &content)
{
	std::error_code ec;
	fs::create_directories(target.parent_path(), ec);
	if (ec)
		return false;

	const fs::path tmp = target.parent_path() / (target.filename().string() + ".tmp");
#ifndef _WIN32
	const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0)
		return false;
	const char *ptr = content.data();
	size_t rem = content.size();
	while (rem > 0) {
		const ssize_t n = ::write(fd, ptr, rem);
		if (n <= 0) {
			::close(fd);
			fs::remove(tmp, ec);
			return false;
		}
		ptr += n;
		rem -= static_cast<size_t>(n);
	}
	if (::fsync(fd) != 0) {
		::close(fd);
		fs::remove(tmp, ec);
		return false;
	}
	::close(fd);
#else
	{
		std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
		if (!ofs.is_open())
			return false;
		ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
		ofs.flush();
		if (!ofs.good()) {
			ofs.close();
			fs::remove(tmp, ec);
			return false;
		}
	}
#endif

	fs::rename(tmp, target, ec);
	if (ec) {
		fs::remove(tmp, ec);
		return false;
	}
	return true;
}

std::optional<std::string> Store::readFileText(const fs::path &path)
{
	std::ifstream ifs(path, std::ios::binary);
	if (!ifs.is_open())
		return std::nullopt;
	std::ostringstream oss;
	oss << ifs.rdbuf();
	return oss.str();
}

PluginIndex Store::parseIndexJson(const std::string &text)
{
	PluginIndex index;
	try {
		const json j = json::parse(text);
		if (!j.is_object())
			return index;
		index.schema_version = j.value("schema_version", kPluginIndexSchemaVersion);
		if (j.contains("plugins") && j["plugins"].is_object()) {
			for (const auto &[key, item] : j["plugins"].items()) {
				if (!item.is_object())
					continue;
				UserPluginRecord rec;
				rec.module = item.value("module", key);
				if (!isValidModuleName(rec.module))
					continue;
				rec.id = item.value("id", rec.module);
				rec.display_name = item.value("display_name", rec.module);
				rec.version = item.value("version", std::string());
				rec.author = item.value("author", std::string());
				rec.description = item.value("description", std::string());
				rec.repository_url = item.value("repository_url", std::string());
				rec.tier = item.value("tier", std::string("pure-c"));
				rec.abi_version = item.value("abi_version", 0u);
				rec.ndk_major = item.value("ndk_major", 0u);
				rec.min_sdk = item.value("min_sdk", 0u);
				rec.revision = item.value("revision", std::string());
				rec.package_sha256 = item.value("package_sha256", std::string());
				rec.binary_sha256 = item.value("binary_sha256", std::string());
				rec.installed_at = item.value("installed_at", int64_t{0});
				rec.enabled = item.value("enabled", true);
				rec.source_label = item.value("source_label", std::string("local"));
				if (rec.revision.empty())
					continue;
				index.plugins[rec.module] = std::move(rec);
			}
		}
	} catch (const std::exception &) {
		return PluginIndex{};
	}
	return index;
}

std::string Store::serializeIndexJson(const PluginIndex &index)
{
	json root;
	root["schema_version"] = index.schema_version;
	json plugins = json::object();
	for (const auto &[module, rec] : index.plugins) {
		json item;
		item["module"] = rec.module;
		item["id"] = rec.id;
		item["display_name"] = rec.display_name;
		item["version"] = rec.version;
		item["author"] = rec.author;
		item["description"] = rec.description;
		item["repository_url"] = rec.repository_url;
		item["tier"] = rec.tier;
		item["abi_version"] = rec.abi_version;
		item["ndk_major"] = rec.ndk_major;
		item["min_sdk"] = rec.min_sdk;
		item["revision"] = rec.revision;
		item["package_sha256"] = rec.package_sha256;
		item["binary_sha256"] = rec.binary_sha256;
		item["installed_at"] = rec.installed_at;
		item["enabled"] = rec.enabled;
		item["source_label"] = rec.source_label;
		plugins[module] = std::move(item);
	}
	root["plugins"] = std::move(plugins);
	return root.dump(2) + "\n";
}

BootState Store::parseBootStateJson(const std::string &text)
{
	BootState st;
	try {
		const json j = json::parse(text);
		if (!j.is_object())
			return st;
		st.stage = stageFromString(j.value("stage", std::string(kStageIdle)));
		st.loading_module = j.value("loading_module", std::string());
		st.consecutive_failures = j.value("consecutive_failures", 0);
		st.backgrounded_during_boot = j.value("backgrounded_during_boot", false);
		st.last_recovery_notice = j.value("last_recovery_notice", std::string());
		st.boot_id = j.value("boot_id", uint64_t{0});
	} catch (const std::exception &) {
		return BootState{};
	}
	return st;
}

std::string Store::serializeBootStateJson(const BootState &state)
{
	json j;
	j["stage"] = stageToString(state.stage);
	j["loading_module"] = state.loading_module;
	j["consecutive_failures"] = state.consecutive_failures;
	j["backgrounded_during_boot"] = state.backgrounded_during_boot;
	j["last_recovery_notice"] = state.last_recovery_notice;
	j["boot_id"] = state.boot_id;
	return j.dump(2) + "\n";
}

PluginIndex Store::loadActiveIndex() const
{
	const auto text = readFileText(indexPath());
	return text ? parseIndexJson(*text) : PluginIndex{};
}

PluginIndex Store::loadLkgIndex() const
{
	const auto text = readFileText(lkgIndexPath());
	return text ? parseIndexJson(*text) : PluginIndex{};
}

bool Store::saveActiveIndexAtomic(const PluginIndex &index) const
{
	return ensureLayout() && writeFileAtomic(indexPath(), serializeIndexJson(index));
}

bool Store::saveLkgIndexAtomic(const PluginIndex &index) const
{
	return ensureLayout() && writeFileAtomic(lkgIndexPath(), serializeIndexJson(index));
}

BootState Store::loadBootState() const
{
	const auto text = readFileText(bootStatePath());
	return text ? parseBootStateJson(*text) : BootState{};
}

bool Store::saveBootStateAtomic(const BootState &state) const
{
	return ensureLayout() && writeFileAtomic(bootStatePath(), serializeBootStateJson(state));
}

BootRecoveryResult Store::prepareBootBeforePluginLoad(bool alreadySafeMode)
{
	BootRecoveryResult res;
	if (!ensureLayout())
		return res;

	if (alreadySafeMode) {
		logInfo("Safe mode active; skipping user-plugin boot state transition");
		return res;
	}

	PluginIndex active = loadActiveIndex();
	const PluginIndex lkg = loadLkgIndex();
	BootState prev = loadBootState();

	const bool hadDirtyStartup = (prev.stage != BootStage::Idle && prev.stage != BootStage::Healthy) &&
				     !prev.backgrounded_during_boot;

	BootState next = prev;
	next.boot_id = nowEpochMillis();
	next.backgrounded_during_boot = false;
	next.loading_module.clear();

	if (hadDirtyStartup) {
		next.consecutive_failures = prev.consecutive_failures + 1;
		logWarn("Detected unclean exit during plugin startup stage=" + stageToString(prev.stage) +
			" module=" + prev.loading_module +
			" consecutive_failures=" + std::to_string(next.consecutive_failures));

		if (prev.stage == BootStage::Loading && !prev.loading_module.empty()) {
			const std::string &mod = prev.loading_module;
			auto itActive = active.plugins.find(mod);
			auto itLkg = lkg.plugins.find(mod);
			if (itActive != active.plugins.end() && itLkg != lkg.plugins.end() &&
			    itLkg->second.revision != itActive->second.revision &&
			    fs::is_regular_file(binaryFile(mod, itLkg->second.revision))) {
				itActive->second = itLkg->second;
				saveActiveIndexAtomic(active);
				res.rolled_back_module = mod;
				res.notice = "插件 \"" + mod + "\" 上次加载异常，已自动回滚到上一个可用版本。";
			} else if (itActive != active.plugins.end() && itActive->second.enabled) {
				itActive->second.enabled = false;
				saveActiveIndexAtomic(active);
				res.disabled_module = mod;
				res.notice = "插件 \"" + mod + "\" 上次加载异常，已自动禁用以保护主程序启动。";
			}
		} else {
			/* Late startup crash (post_load / scene_init / pre-healthy window). */
			if (active != lkg) {
				saveActiveIndexAtomic(lkg);
				res.rolled_back_to_lkg = true;
				res.notice = "上次启动在插件生效阶段异常退出，已自动回滚到上一个健康插件配置。";
			} else if (next.consecutive_failures >= 2) {
				res.force_safe_mode = true;
				res.notice = "检测到启动阶段连续异常退出，已自动进入安全模式（所有第三方插件已暂停）。";
			}
		}

		if (next.consecutive_failures >= 3 && !res.force_safe_mode) {
			res.force_safe_mode = true;
			res.notice = "检测到连续多次启动异常，已自动进入安全模式（所有第三方插件已暂停）。";
		}

		if (!res.notice.empty())
			next.last_recovery_notice = res.notice;
	}

	/* Only enter active boot tracking when there is at least one enabled user plugin. */
	const PluginIndex effective = loadActiveIndex();
	syncCurrentSymlinks(effective);
	const bool hasEnabledUserPlugins = std::any_of(
		effective.plugins.begin(), effective.plugins.end(),
		[](const auto &kv) { return kv.second.enabled; });

	if (res.force_safe_mode) {
		next.stage = BootStage::Idle;
	} else if (hasEnabledUserPlugins) {
		next.stage = BootStage::Loading;
	} else {
		next.stage = BootStage::Healthy;
		next.consecutive_failures = 0;
		/* Keep LKG synchronized when no user plugins are enabled (e.g. after uninstalling last plugin). */
		if (effective != lkg)
			saveLkgIndexAtomic(effective);
	}

	saveBootStateAtomic(next);
	return res;
}

void Store::markLoadingModule(const std::string &moduleName)
{
	BootState st = loadBootState();
	st.stage = BootStage::Loading;
	st.loading_module = moduleName;
	saveBootStateAtomic(st);
}

void Store::markPostLoadStage()
{
	BootState st = loadBootState();
	if (st.stage != BootStage::Loading)
		return;
	st.stage = BootStage::PostLoad;
	st.loading_module.clear();
	saveBootStateAtomic(st);
}

void Store::markSceneInitStage()
{
	BootState st = loadBootState();
	if (st.stage != BootStage::Loading && st.stage != BootStage::PostLoad)
		return;
	st.stage = BootStage::SceneInit;
	st.loading_module.clear();
	saveBootStateAtomic(st);
}

void Store::markAppBackgroundedDuringBoot()
{
	BootState st = loadBootState();
	if (st.stage == BootStage::Idle || st.stage == BootStage::Healthy)
		return;
	st.backgrounded_during_boot = true;
	saveBootStateAtomic(st);
}

bool Store::markBootHealthy()
{
	BootState st = loadBootState();
	if (st.stage == BootStage::Healthy && st.consecutive_failures == 0)
		return true;

	st.stage = BootStage::Healthy;
	st.loading_module.clear();
	st.consecutive_failures = 0;
	st.backgrounded_during_boot = false;
	if (!saveBootStateAtomic(st))
		return false;

	const PluginIndex active = loadActiveIndex();
	saveLkgIndexAtomic(active);
	gcUnusedRevisions();
	return true;
}

std::string Store::consumeRecoveryNotice()
{
	BootState st = loadBootState();
	std::string notice = st.last_recovery_notice;
	if (!notice.empty()) {
		st.last_recovery_notice.clear();
		saveBootStateAtomic(st);
	}
	return notice;
}

bool Store::registerInstalledRevision(const UserPluginRecord &record) const
{
	if (!isValidModuleName(record.module) || record.revision.empty())
		return false;
	PluginIndex active = loadActiveIndex();
	active.plugins[record.module] = record;
	return saveActiveIndexAtomic(active);
}

bool Store::uninstallPlugin(const std::string &moduleName) const
{
	PluginIndex active = loadActiveIndex();
	if (active.plugins.erase(moduleName) == 0)
		return false;
	return saveActiveIndexAtomic(active);
}

bool Store::rollbackPluginToLkg(const std::string &moduleName) const
{
	const PluginIndex lkg = loadLkgIndex();
	auto itLkg = lkg.plugins.find(moduleName);
	if (itLkg == lkg.plugins.end())
		return false;
	if (!fs::is_regular_file(binaryFile(moduleName, itLkg->second.revision)))
		return false;
	PluginIndex active = loadActiveIndex();
	active.plugins[moduleName] = itLkg->second;
	return saveActiveIndexAtomic(active);
}

bool Store::hasRollbackRevision(const std::string &moduleName) const
{
	const PluginIndex active = loadActiveIndex();
	const PluginIndex lkg = loadLkgIndex();
	auto itLkg = lkg.plugins.find(moduleName);
	if (itLkg == lkg.plugins.end())
		return false;
	auto itActive = active.plugins.find(moduleName);
	if (itActive != active.plugins.end() && itActive->second.revision == itLkg->second.revision)
		return false;
	return fs::is_regular_file(binaryFile(moduleName, itLkg->second.revision));
}

bool Store::setPluginEnabled(const std::string &moduleName, bool enabled) const
{
	PluginIndex active = loadActiveIndex();
	auto it = active.plugins.find(moduleName);
	if (it == active.plugins.end())
		return false;
	it->second.enabled = enabled;
	return saveActiveIndexAtomic(active);
}

std::vector<UserPluginRecord> Store::listInstalledPlugins() const
{
	const PluginIndex active = loadActiveIndex();
	std::vector<UserPluginRecord> out;
	out.reserve(active.plugins.size());
	for (const auto &[_, rec] : active.plugins)
		out.push_back(rec);
	return out;
}

int Store::gcUnusedRevisions() const
{
	const fs::path storeRoot = rootDir_ / "store";
	std::error_code ec;
	if (!fs::is_directory(storeRoot, ec))
		return 0;

	const PluginIndex active = loadActiveIndex();
	const PluginIndex lkg = loadLkgIndex();

	std::set<std::pair<std::string, std::string>> keep;
	for (const auto &[mod, rec] : active.plugins)
		keep.emplace(mod, rec.revision);
	for (const auto &[mod, rec] : lkg.plugins)
		keep.emplace(mod, rec.revision);

	int removed = 0;
	for (const auto &modEntry : fs::directory_iterator(storeRoot, ec)) {
		if (!modEntry.is_directory(ec))
			continue;
		const std::string mod = modEntry.path().filename().string();
		bool modHasKept = false;
		for (const auto &revEntry : fs::directory_iterator(modEntry.path(), ec)) {
			const std::string rev = revEntry.path().filename().string();
			if (keep.count({mod, rev}) > 0) {
				modHasKept = true;
				continue;
			}
			std::error_code rmEc;
			fs::remove_all(revEntry.path(), rmEc);
			if (!rmEc)
				++removed;
		}
		if (!modHasKept) {
			std::error_code rmEc;
			fs::remove(modEntry.path(), rmEc);
		}
	}
	return removed;
}

bool isReservedBundledModule(std::string_view moduleName)
{
	std::lock_guard<std::mutex> lk(g_reservedMutex);
	loadDefaultReservedModulesLocked();
	return g_reservedModules.count(std::string(moduleName)) > 0;
}

void setReservedBundledModulesForTest(std::set<std::string> names)
{
	std::lock_guard<std::mutex> lk(g_reservedMutex);
	g_reservedLoaded = true;
	g_reservedModules = std::move(names);
}

BootRecoveryResult prepareAndroidPluginBoot(bool alreadySafeMode)
{
	const fs::path root = Store::defaultRootFromEnv();
	if (root.empty())
		return {};
	Store store(root);
	store.gcUnusedRevisions();
	const BootRecoveryResult res = store.prepareBootBeforePluginLoad(alreadySafeMode);
	{
		std::lock_guard<std::mutex> lk(g_bootMutex);
		g_bootActive = !alreadySafeMode && !res.force_safe_mode;
	}
	return res;
}

void markAndroidPluginLoadingModule(const std::string &moduleName)
{
	const fs::path root = Store::defaultRootFromEnv();
	if (root.empty())
		return;
	Store(root).markLoadingModule(moduleName);
}

void markAndroidPluginPostLoad()
{
	const fs::path root = Store::defaultRootFromEnv();
	if (root.empty())
		return;
	Store(root).markPostLoadStage();
}

void markAndroidPluginSceneInit()
{
	const fs::path root = Store::defaultRootFromEnv();
	if (root.empty())
		return;
	Store(root).markSceneInitStage();
}

void markAndroidPluginAppBackgrounded()
{
	{
		std::lock_guard<std::mutex> lk(g_bootMutex);
		if (!g_bootActive)
			return;
	}
	const fs::path root = Store::defaultRootFromEnv();
	if (root.empty())
		return;
	Store(root).markAppBackgroundedDuringBoot();
}

void markAndroidPluginBootHealthy()
{
	{
		std::lock_guard<std::mutex> lk(g_bootMutex);
		g_bootActive = false;
	}
	const fs::path root = Store::defaultRootFromEnv();
	if (root.empty())
		return;
	Store(root).markBootHealthy();
}

std::string consumeAndroidPluginRecoveryNotice()
{
	const fs::path root = Store::defaultRootFromEnv();
	if (root.empty())
		return {};
	return Store(root).consumeRecoveryNotice();
}

} // namespace OBSAndroidPlugin
