/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "OBSAndroidPluginStore.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <memory>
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
std::unique_ptr<Store> g_bootStore;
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

std::string jsonStringOr(const json &obj, const char *key, const std::string &fallback = {})
{
	auto it = obj.find(key);
	if (it != obj.end() && it->is_string())
		return it->get<std::string>();
	return fallback;
}

uint32_t jsonU32Or(const json &obj, const char *key, uint32_t fallback = 0u)
{
	auto it = obj.find(key);
	if (it != obj.end() && it->is_number_unsigned())
		return it->get<uint32_t>();
	return fallback;
}

int64_t jsonI64Or(const json &obj, const char *key, int64_t fallback = 0)
{
	auto it = obj.find(key);
	if (it != obj.end() && it->is_number_integer())
		return it->get<int64_t>();
	return fallback;
}

bool jsonBoolOr(const json &obj, const char *key, bool fallback = false)
{
	auto it = obj.find(key);
	if (it != obj.end() && it->is_boolean())
		return it->get<bool>();
	return fallback;
}

void parseRecordMap(const json &mapObj, std::map<std::string, UserPluginRecord> &dest)
{
	if (!mapObj.is_object())
		return;
	for (const auto &[key, item] : mapObj.items()) {
		if (!item.is_object())
			continue;
		UserPluginRecord rec;
		rec.module = jsonStringOr(item, "module", key);
		if (!Store::isValidModuleName(rec.module))
			continue;
		rec.id = jsonStringOr(item, "id", rec.module);
		rec.display_name = jsonStringOr(item, "display_name", rec.module);
		rec.version = jsonStringOr(item, "version");
		rec.author = jsonStringOr(item, "author");
		rec.porter = jsonStringOr(item, "porter");
		rec.description = jsonStringOr(item, "description");
		rec.repository_url = jsonStringOr(item, "repository_url");
		rec.tier = jsonStringOr(item, "tier", "pure-c");
		rec.qt_version = jsonStringOr(item, "qt_version");
		rec.abi_version = jsonU32Or(item, "abi_version", 0u);
		rec.ndk_major = jsonU32Or(item, "ndk_major", 0u);
		rec.min_sdk = jsonU32Or(item, "min_sdk", 0u);
		rec.revision = jsonStringOr(item, "revision");
		rec.package_sha256 = jsonStringOr(item, "package_sha256");
		rec.binary_sha256 = jsonStringOr(item, "binary_sha256");
		rec.content_sha256 = jsonStringOr(item, "content_sha256");
		rec.installed_at = jsonI64Or(item, "installed_at", 0);
		rec.enabled = jsonBoolOr(item, "enabled", true);
		rec.source_label = jsonStringOr(item, "source_label", "local");
		if (rec.revision.empty())
			continue;
		dest[rec.module] = std::move(rec);
	}
}

json serializeRecordMap(const std::map<std::string, UserPluginRecord> &src)
{
	json out = json::object();
	for (const auto &[module, rec] : src) {
		json item;
		item["module"] = rec.module;
		item["id"] = rec.id;
		item["display_name"] = rec.display_name;
		item["version"] = rec.version;
		item["author"] = rec.author;
		if (!rec.porter.empty())
			item["porter"] = rec.porter;
		item["description"] = rec.description;
		item["repository_url"] = rec.repository_url;
		item["tier"] = rec.tier;
		if (!rec.qt_version.empty())
			item["qt_version"] = rec.qt_version;
		item["abi_version"] = rec.abi_version;
		item["ndk_major"] = rec.ndk_major;
		item["min_sdk"] = rec.min_sdk;
		item["revision"] = rec.revision;
		item["package_sha256"] = rec.package_sha256;
		item["binary_sha256"] = rec.binary_sha256;
		item["content_sha256"] = rec.content_sha256;
		item["installed_at"] = rec.installed_at;
		item["enabled"] = rec.enabled;
		item["source_label"] = rec.source_label;
		out[module] = std::move(item);
	}
	return out;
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

fs::path Store::revisionSealFile(const std::string &module, const std::string &revision) const
{
	return revisionDir(module, revision) / ".revision-seal";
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
		if (auto it = j.find("schema_version"); it != j.end() && it->is_number_integer())
			index.schema_version = it->get<int>();
		if (auto it = j.find("plugins"); it != j.end())
			parseRecordMap(*it, index.plugins);
		if (auto it = j.find("previous_revisions"); it != j.end())
			parseRecordMap(*it, index.previous_revisions);
	} catch (const std::exception &) {
		return PluginIndex{};
	}
	return index;
}

std::string Store::serializeIndexJson(const PluginIndex &index)
{
	json root;
	root["schema_version"] = index.schema_version;
	root["plugins"] = serializeRecordMap(index.plugins);
	if (!index.previous_revisions.empty())
		root["previous_revisions"] = serializeRecordMap(index.previous_revisions);
	return root.dump(2) + "\n";
}

BootState Store::parseBootStateJson(const std::string &text)
{
	BootState st;
	try {
		const json j = json::parse(text);
		if (!j.is_object())
			return st;
		st.stage = stageFromString(jsonStringOr(j, "stage", kStageIdle));
		st.loading_module = jsonStringOr(j, "loading_module");
		if (auto it = j.find("consecutive_failures"); it != j.end() && it->is_number_integer())
			st.consecutive_failures = it->get<int>();
		st.backgrounded_during_boot = jsonBoolOr(j, "backgrounded_during_boot", false);
		st.last_recovery_notice = jsonStringOr(j, "last_recovery_notice");
		if (auto it = j.find("boot_id"); it != j.end() && it->is_number_unsigned())
			st.boot_id = it->get<uint64_t>();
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
	PluginIndex activeOnly;
	activeOnly.schema_version = index.schema_version;
	activeOnly.plugins = index.plugins;
	return ensureLayout() && writeFileAtomic(indexPath(), serializeIndexJson(activeOnly));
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

BootRecoveryResult Store::prepareBootBeforePluginLoad(bool alreadySafeMode, uint32_t hostAbi,
						      std::string_view hostQtVersion)
{
	BootRecoveryResult res;
	bootVerifiedModules_.clear();
	bootFailedModules_.clear();
	bootFrozenIndex_ = PluginIndex{};
	bootSessionActive_ = false;
	bootSessionSafeMode_ = alreadySafeMode;

	if (!ensureLayout())
		return res;

	if (alreadySafeMode) {
		logInfo("Safe mode active; skipping user-plugin boot state transition and LKG promotion");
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
			const auto fallback = rollbackTargetFor(mod, hostAbi, hostQtVersion);
			if (itActive != active.plugins.end() && fallback.has_value()) {
				itActive->second = *fallback;
				saveActiveIndexAtomic(active);
				res.rolled_back_module = mod;
				res.notice = "@rollback_module:" + mod;
			} else if (itActive != active.plugins.end() && itActive->second.enabled) {
				itActive->second.enabled = false;
				saveActiveIndexAtomic(active);
				res.disabled_module = mod;
				res.notice = "@disable_module:" + mod;
			}
		} else {
			/* Late startup crash (post_load / scene_init / pre-healthy window). */
			if (active.plugins != lkg.plugins) {
				saveActiveIndexAtomic(lkg);
				res.rolled_back_to_lkg = true;
				res.notice = "@rollback_lkg";
			} else if (next.consecutive_failures >= 2) {
				res.force_safe_mode = true;
				res.notice = "@safe_mode";
			}
		}

		if (next.consecutive_failures >= 3 && !res.force_safe_mode) {
			res.force_safe_mode = true;
			res.notice = "@safe_mode";
		}

		if (!res.notice.empty())
			next.last_recovery_notice = res.notice;
	}

	const PluginIndex effective = loadActiveIndex();
	syncCurrentSymlinks(effective);

	const bool hasEnabledUserPlugins = std::any_of(
		effective.plugins.begin(), effective.plugins.end(),
		[](const auto &kv) { return kv.second.enabled; });

	if (res.force_safe_mode) {
		bootSessionSafeMode_ = true;
		bootSessionActive_ = false;
		next.stage = BootStage::Idle;
	} else {
		bootFrozenIndex_ = effective;
		bootSessionSafeMode_ = false;
		bootSessionActive_ = true;
		if (hasEnabledUserPlugins) {
			next.stage = BootStage::Loading;
		} else {
			next.stage = BootStage::Healthy;
			next.consecutive_failures = 0;
			/* Synchronize LKG when no user plugins are enabled (e.g. uninstalled last plugin). */
			PluginIndex nextLkg = lkg;
			bool lkgChanged = false;
			for (auto it = nextLkg.plugins.begin(); it != nextLkg.plugins.end();) {
				if (effective.plugins.count(it->first) == 0) {
					nextLkg.previous_revisions.erase(it->first);
					it = nextLkg.plugins.erase(it);
					lkgChanged = true;
				} else {
					++it;
				}
			}
			if (lkgChanged)
				saveLkgIndexAtomic(nextLkg);
		}
	}

	saveBootStateAtomic(next);
	return res;
}

void Store::markLoadingModule(const std::string &moduleName)
{
	if (!bootSessionActive_ || bootSessionSafeMode_)
		return;
	BootState st = loadBootState();
	st.stage = BootStage::Loading;
	st.loading_module = moduleName;
	saveBootStateAtomic(st);
}

void Store::markModuleLoadVerified(const std::string &moduleName)
{
	if (!bootSessionActive_ || bootSessionSafeMode_)
		return;
	bootFailedModules_.erase(moduleName);
	bootVerifiedModules_.insert(moduleName);
}

void Store::markModuleLoadFailed(const std::string &moduleName)
{
	if (!bootSessionActive_ || bootSessionSafeMode_)
		return;
	bootVerifiedModules_.erase(moduleName);
	bootFailedModules_.insert(moduleName);
	logWarn("Recorded plugin load/init failure for '" + moduleName + "'; LKG will not be overwritten");
}

void Store::markPostLoadStage()
{
	if (!bootSessionActive_ || bootSessionSafeMode_)
		return;
	BootState st = loadBootState();
	if (st.stage != BootStage::Loading)
		return;
	st.stage = BootStage::PostLoad;
	st.loading_module.clear();
	saveBootStateAtomic(st);
}

void Store::markSceneInitStage()
{
	if (!bootSessionActive_ || bootSessionSafeMode_)
		return;
	BootState st = loadBootState();
	if (st.stage != BootStage::Loading && st.stage != BootStage::PostLoad)
		return;
	st.stage = BootStage::SceneInit;
	st.loading_module.clear();
	saveBootStateAtomic(st);
}

void Store::markAppBackgroundedDuringBoot()
{
	if (!bootSessionActive_ || bootSessionSafeMode_)
		return;
	BootState st = loadBootState();
	if (st.stage == BootStage::Idle || st.stage == BootStage::Healthy)
		return;
	if (!st.backgrounded_during_boot) {
		st.backgrounded_during_boot = true;
		saveBootStateAtomic(st);
	}
}

void Store::markAppForegroundedDuringBoot()
{
	if (!bootSessionActive_ || bootSessionSafeMode_)
		return;
	BootState st = loadBootState();
	if (st.stage == BootStage::Idle || st.stage == BootStage::Healthy)
		return;
	if (st.backgrounded_during_boot) {
		st.backgrounded_during_boot = false;
		saveBootStateAtomic(st);
	}
}

bool Store::markBootHealthy()
{
	/* Never promote LKG in Safe Mode or without an active normal boot snapshot. */
	if (bootSessionSafeMode_ || !bootSessionActive_)
		return false;

	BootState st = loadBootState();
	st.stage = BootStage::Healthy;
	st.loading_module.clear();
	st.consecutive_failures = 0;
	st.backgrounded_during_boot = false;
	if (!saveBootStateAtomic(st))
		return false;

	/* Promote ONLY modules from the frozen boot snapshot that were verified to
	 * load & initialize cleanly. Failed modules preserve their prior LKG entry,
	 * and newly installed pending revisions are never prematurely promoted. */
	PluginIndex nextLkg = loadLkgIndex();

	for (const auto &[mod, rec] : bootFrozenIndex_.plugins) {
		if (!rec.enabled) {
			/* Keep prior verified LKG revision intact when disabled; only sync enabled flag
			 * if LKG already points to the same revision. */
			auto itLkg = nextLkg.plugins.find(mod);
			if (itLkg != nextLkg.plugins.end() && itLkg->second.revision == rec.revision)
				itLkg->second.enabled = false;
			continue;
		}
		if (bootFailedModules_.count(mod) > 0 || bootVerifiedModules_.count(mod) == 0) {
			logWarn("Skipping LKG promotion for unverified/failed module '" + mod + "' (rev=" + rec.revision +
				")");
			continue;
		}
		auto itLkg = nextLkg.plugins.find(mod);
		if (itLkg != nextLkg.plugins.end() && itLkg->second.revision != rec.revision) {
			/* Preserve the prior known-good revision so manual rollback stays available. */
			nextLkg.previous_revisions[mod] = itLkg->second;
		}
		nextLkg.plugins[mod] = rec;
	}

	/* Remove modules that were uninstalled before this healthy boot. */
	for (auto it = nextLkg.plugins.begin(); it != nextLkg.plugins.end();) {
		if (bootFrozenIndex_.plugins.count(it->first) == 0) {
			nextLkg.previous_revisions.erase(it->first);
			it = nextLkg.plugins.erase(it);
		} else {
			++it;
		}
	}

	/* Drop previous_revisions entries whose binary no longer exists or duplicates current LKG. */
	for (auto it = nextLkg.previous_revisions.begin(); it != nextLkg.previous_revisions.end();) {
		auto itCur = nextLkg.plugins.find(it->first);
		std::error_code ec;
		const bool sameAsCur = (itCur != nextLkg.plugins.end() && itCur->second.revision == it->second.revision);
		if (itCur == nextLkg.plugins.end() || sameAsCur ||
		    !fs::is_regular_file(binaryFile(it->first, it->second.revision), ec)) {
			it = nextLkg.previous_revisions.erase(it);
		} else {
			++it;
		}
	}

	saveLkgIndexAtomic(nextLkg);
	bootSessionActive_ = false;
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
	UserPluginRecord next = record;
	if (auto it = active.plugins.find(record.module); it != active.plugins.end()) {
		/* Preserve the user's explicit enable/disable authorization across upgrades/reinstalls. */
		next.enabled = it->second.enabled;
	}
	active.plugins[record.module] = std::move(next);
	return saveActiveIndexAtomic(active);
}

bool Store::uninstallPlugin(const std::string &moduleName) const
{
	PluginIndex active = loadActiveIndex();
	if (active.plugins.erase(moduleName) == 0)
		return false;
	return saveActiveIndexAtomic(active);
}

std::optional<UserPluginRecord> Store::rollbackTargetFor(const std::string &moduleName, uint32_t hostAbi,
							 std::string_view hostQtVersion) const
{
	const PluginIndex active = loadActiveIndex();
	const PluginIndex lkg = loadLkgIndex();
	const auto itActive = active.plugins.find(moduleName);
	const std::string activeRev = (itActive != active.plugins.end()) ? itActive->second.revision : std::string();

	auto isUsableTarget = [&](const UserPluginRecord &cand) {
		std::error_code ec;
		if (cand.revision == activeRev)
			return false;
		if (!fs::is_regular_file(binaryFile(moduleName, cand.revision), ec))
			return false;
		return isRecordCompatibleWithHost(cand, hostAbi, hostQtVersion);
	};

	if (auto itLkg = lkg.plugins.find(moduleName); itLkg != lkg.plugins.end()) {
		if (isUsableTarget(itLkg->second))
			return itLkg->second;
	}
	if (auto itPrev = lkg.previous_revisions.find(moduleName); itPrev != lkg.previous_revisions.end()) {
		if (isUsableTarget(itPrev->second))
			return itPrev->second;
	}
	return std::nullopt;
}

bool Store::rollbackPluginToLkg(const std::string &moduleName, uint32_t hostAbi, std::string_view hostQtVersion) const
{
	const auto target = rollbackTargetFor(moduleName, hostAbi, hostQtVersion);
	if (!target.has_value())
		return false;
	PluginIndex active = loadActiveIndex();
	const auto itPrev = active.plugins.find(moduleName);
	const bool prevEnabled = (itPrev != active.plugins.end()) ? itPrev->second.enabled : true;
	active.plugins[moduleName] = *target;
	active.plugins[moduleName].enabled = prevEnabled;
	return saveActiveIndexAtomic(active);
}

bool Store::hasRollbackRevision(const std::string &moduleName, uint32_t hostAbi, std::string_view hostQtVersion) const
{
	return rollbackTargetFor(moduleName, hostAbi, hostQtVersion).has_value();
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
	for (const auto &[mod, rec] : lkg.previous_revisions)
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

bool parseQtVersionString(std::string_view text, uint32_t &encodedOut)
{
	if (text.empty())
		return false;
	uint32_t parts[3] = {0, 0, 0};
	size_t partIdx = 0;
	size_t digits = 0;
	for (char c : text) {
		if (c == '.') {
			if (digits == 0 || partIdx >= 2)
				return false;
			++partIdx;
			digits = 0;
		} else if (c >= '0' && c <= '9') {
			parts[partIdx] = parts[partIdx] * 10u + static_cast<uint32_t>(c - '0');
			if (parts[partIdx] > 255u)
				return false;
			++digits;
		} else {
			return false;
		}
	}
	if (partIdx != 2 || digits == 0)
		return false;
	encodedOut = (parts[0] << 16) | (parts[1] << 8) | parts[2];
	return encodedOut != 0;
}

std::string formatQtVersion(uint32_t encoded)
{
	if (encoded == 0)
		return {};
	const uint32_t maj = (encoded >> 16) & 0xFFu;
	const uint32_t min = (encoded >> 8) & 0xFFu;
	const uint32_t pat = encoded & 0xFFu;
	return std::to_string(maj) + "." + std::to_string(min) + "." + std::to_string(pat);
}

bool isQtVersionCompatible(uint32_t pluginQt, uint32_t hostQt)
{
	/* Qt 6 patch releases maintain forward and backward binary compatibility
	 * within the same major.minor series (e.g. 6.12.0 <-> 6.12.1). */
	return pluginQt != 0 && hostQt != 0 && ((pluginQt & 0xFFFF00u) == (hostQt & 0xFFFF00u));
}

bool isRecordCompatibleWithHost(const UserPluginRecord &rec, uint32_t hostAbi, std::string_view hostQtVersion,
				std::string *reasonOut)
{
	if (rec.abi_version != hostAbi) {
		if (reasonOut)
			*reasonOut = "ABI mismatch";
		return false;
	}
	if (rec.tier == "pure-c")
		return true;
	if (rec.tier == "qt-ui") {
		uint32_t pluginQt = 0;
		uint32_t hostQt = 0;
		if (!parseQtVersionString(hostQtVersion, hostQt) || !parseQtVersionString(rec.qt_version, pluginQt) ||
		    !isQtVersionCompatible(pluginQt, hostQt)) {
			if (reasonOut) {
				if (rec.qt_version.empty()) {
					*reasonOut = "Missing Qt version";
				} else if (pluginQt != 0) {
					const uint32_t maj = (pluginQt >> 16) & 0xFFu;
					const uint32_t min = (pluginQt >> 8) & 0xFFu;
					*reasonOut = "Requires Qt " + std::to_string(maj) + "." + std::to_string(min) +
						     ".x (plugin " + rec.qt_version + ")";
				} else {
					*reasonOut = "Requires Qt " + rec.qt_version;
				}
			}
			return false;
		}
		return true;
	}
	if (reasonOut)
		*reasonOut = "Unsupported plugin tier";
	return false;
}

BootRecoveryResult prepareAndroidPluginBoot(bool alreadySafeMode, uint32_t hostAbi,
					    std::string_view hostQtVersion)
{
	const fs::path root = Store::defaultRootFromEnv();
	if (root.empty())
		return {};
	std::lock_guard<std::mutex> lk(g_bootMutex);
	g_bootStore = std::make_unique<Store>(root);
	if (!alreadySafeMode)
		g_bootStore->gcUnusedRevisions();
	const BootRecoveryResult res =
		g_bootStore->prepareBootBeforePluginLoad(alreadySafeMode, hostAbi, hostQtVersion);
	g_bootActive = !alreadySafeMode && !res.force_safe_mode;
	return res;
}

PluginIndex getAndroidFrozenBootIndex()
{
	std::lock_guard<std::mutex> lk(g_bootMutex);
	if (g_bootStore)
		return g_bootStore->frozenBootIndex();
	const fs::path root = Store::defaultRootFromEnv();
	return root.empty() ? PluginIndex{} : Store(root).loadActiveIndex();
}

void markAndroidPluginLoadingModule(const std::string &moduleName)
{
	std::lock_guard<std::mutex> lk(g_bootMutex);
	if (g_bootStore)
		g_bootStore->markLoadingModule(moduleName);
}

void markAndroidPluginModuleVerified(const std::string &moduleName)
{
	std::lock_guard<std::mutex> lk(g_bootMutex);
	if (g_bootStore)
		g_bootStore->markModuleLoadVerified(moduleName);
}

void markAndroidPluginModuleFailed(const std::string &moduleName)
{
	std::lock_guard<std::mutex> lk(g_bootMutex);
	if (g_bootStore)
		g_bootStore->markModuleLoadFailed(moduleName);
}

void markAndroidPluginPostLoad()
{
	std::lock_guard<std::mutex> lk(g_bootMutex);
	if (g_bootStore)
		g_bootStore->markPostLoadStage();
}

void markAndroidPluginSceneInit()
{
	std::lock_guard<std::mutex> lk(g_bootMutex);
	if (g_bootStore)
		g_bootStore->markSceneInitStage();
}

void markAndroidPluginAppBackgrounded()
{
	std::lock_guard<std::mutex> lk(g_bootMutex);
	if (g_bootActive && g_bootStore)
		g_bootStore->markAppBackgroundedDuringBoot();
}

void markAndroidPluginAppForegrounded()
{
	std::lock_guard<std::mutex> lk(g_bootMutex);
	if (g_bootActive && g_bootStore)
		g_bootStore->markAppForegroundedDuringBoot();
}

bool markAndroidPluginBootHealthy()
{
	std::lock_guard<std::mutex> lk(g_bootMutex);
	if (!g_bootActive || !g_bootStore)
		return false;
	const bool ok = g_bootStore->markBootHealthy();
	if (ok)
		g_bootActive = false;
	return ok;
}

bool isAndroidPluginBootActive()
{
	std::lock_guard<std::mutex> lk(g_bootMutex);
	return g_bootActive;
}

std::string consumeAndroidPluginRecoveryNotice()
{
	std::lock_guard<std::mutex> lk(g_bootMutex);
	if (g_bootStore)
		return g_bootStore->consumeRecoveryNotice();
	const fs::path root = Store::defaultRootFromEnv();
	return root.empty() ? std::string() : Store(root).consumeRecoveryNotice();
}

} // namespace OBSAndroidPlugin
