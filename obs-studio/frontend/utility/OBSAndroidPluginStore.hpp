/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace OBSAndroidPlugin {

inline constexpr int kPluginIndexSchemaVersion = 1;
inline constexpr uint32_t kHostAbiVersion = 1u;
inline constexpr uint32_t kHostNdkMajor = 30u;
inline constexpr uint32_t kHostMinSdk = 29u;

struct UserPluginRecord {
	std::string module;
	std::string id;
	std::string display_name;
	std::string version;
	std::string author;
	std::string porter;
	std::string description;
	std::string repository_url;
	std::string tier = "pure-c";
	std::string qt_version;
	uint32_t abi_version = kHostAbiVersion;
	uint32_t ndk_major = kHostNdkMajor;
	uint32_t min_sdk = kHostMinSdk;
	std::string revision;
	std::string package_sha256;
	std::string binary_sha256;
	std::string content_sha256;
	int64_t installed_at = 0;
	bool enabled = true;
	std::string source_label = "local";

	bool operator==(const UserPluginRecord &other) const
	{
		return module == other.module && id == other.id && display_name == other.display_name &&
		       version == other.version && author == other.author && porter == other.porter &&
		       description == other.description && repository_url == other.repository_url &&
		       tier == other.tier && qt_version == other.qt_version && abi_version == other.abi_version &&
		       ndk_major == other.ndk_major && min_sdk == other.min_sdk && revision == other.revision &&
		       package_sha256 == other.package_sha256 && binary_sha256 == other.binary_sha256 &&
		       content_sha256 == other.content_sha256 && installed_at == other.installed_at &&
		       enabled == other.enabled && source_label == other.source_label;
	}
	bool operator!=(const UserPluginRecord &other) const { return !(*this == other); }
};

struct PluginIndex {
	int schema_version = kPluginIndexSchemaVersion;
	std::map<std::string, UserPluginRecord> plugins;
	/* Stored in index.lkg.json to retain one independent prior known-good revision
	 * per module so users can still roll back manually after an upgrade succeeds. */
	std::map<std::string, UserPluginRecord> previous_revisions;

	bool operator==(const PluginIndex &other) const
	{
		return schema_version == other.schema_version && plugins == other.plugins &&
		       previous_revisions == other.previous_revisions;
	}
	bool operator!=(const PluginIndex &other) const { return !(*this == other); }
};

enum class BootStage {
	Idle,
	Loading,
	PostLoad,
	SceneInit,
	Healthy,
};

struct BootState {
	BootStage stage = BootStage::Idle;
	std::string loading_module;
	int consecutive_failures = 0;
	bool backgrounded_during_boot = false;
	std::string last_recovery_notice;
	uint64_t boot_id = 0;
};

struct BootRecoveryResult {
	bool force_safe_mode = false;
	bool rolled_back_to_lkg = false;
	std::string disabled_module;
	std::string rolled_back_module;
	std::string notice;
};

class Store {
public:
	explicit Store(std::filesystem::path rootDir);

	static std::filesystem::path defaultRootFromEnv();
	static bool isValidModuleName(std::string_view name);

	const std::filesystem::path &rootDir() const { return rootDir_; }
	std::filesystem::path indexPath() const { return rootDir_ / "index.json"; }
	std::filesystem::path lkgIndexPath() const { return rootDir_ / "index.lkg.json"; }
	std::filesystem::path bootStatePath() const { return rootDir_ / "boot-state.json"; }
	std::filesystem::path revisionDir(const std::string &module, const std::string &revision) const;
	std::filesystem::path binaryDir(const std::string &module, const std::string &revision) const;
	std::filesystem::path binaryFile(const std::string &module, const std::string &revision) const;
	std::filesystem::path dataDir(const std::string &module, const std::string &revision) const;
	std::filesystem::path revisionSealFile(const std::string &module, const std::string &revision) const;
	std::filesystem::path currentModuleLink(const std::string &module) const;
	std::filesystem::path stableDataDir(const std::string &module, const std::string &revision) const;
	void syncCurrentSymlinks(const PluginIndex &active) const;

	bool ensureLayout() const;

	PluginIndex loadActiveIndex() const;
	PluginIndex loadLkgIndex() const;
	bool saveActiveIndexAtomic(const PluginIndex &index) const;
	bool saveLkgIndexAtomic(const PluginIndex &index) const;

	BootState loadBootState() const;
	bool saveBootStateAtomic(const BootState &state) const;

	/* Boot lifecycle & crash recovery.
	 * Freezes the boot-loaded index snapshot; Safe Mode never promotes LKG. */
	BootRecoveryResult prepareBootBeforePluginLoad(bool alreadySafeMode, uint32_t hostAbi = kHostAbiVersion,
						       std::string_view hostQtVersion = {});
	const PluginIndex &frozenBootIndex() const { return bootFrozenIndex_; }
	void markLoadingModule(const std::string &moduleName);
	void markModuleLoadVerified(const std::string &moduleName);
	void markModuleLoadFailed(const std::string &moduleName);
	void markPostLoadStage();
	void markSceneInitStage();
	void markAppBackgroundedDuringBoot();
	void markAppForegroundedDuringBoot();
	bool markBootHealthy();
	std::string consumeRecoveryNotice();

	/* Management operations (immutable revisions; take effect on next launch). */
	bool registerInstalledRevision(const UserPluginRecord &record) const;
	bool uninstallPlugin(const std::string &moduleName) const;
	bool rollbackPluginToLkg(const std::string &moduleName, uint32_t hostAbi = kHostAbiVersion,
				 std::string_view hostQtVersion = {}) const;
	bool hasRollbackRevision(const std::string &moduleName, uint32_t hostAbi = kHostAbiVersion,
				 std::string_view hostQtVersion = {}) const;
	std::optional<UserPluginRecord> rollbackTargetFor(const std::string &moduleName,
							  uint32_t hostAbi = kHostAbiVersion,
							  std::string_view hostQtVersion = {}) const;
	bool setPluginEnabled(const std::string &moduleName, bool enabled) const;
	std::vector<UserPluginRecord> listInstalledPlugins() const;
	int gcUnusedRevisions() const;

private:
	std::filesystem::path rootDir_;
	bool bootSessionActive_ = false;
	bool bootSessionSafeMode_ = false;
	PluginIndex bootFrozenIndex_;
	std::set<std::string> bootVerifiedModules_;
	std::set<std::string> bootFailedModules_;

	static bool writeFileAtomic(const std::filesystem::path &target, const std::string &content);
	static std::optional<std::string> readFileText(const std::filesystem::path &path);
	static PluginIndex parseIndexJson(const std::string &text);
	static std::string serializeIndexJson(const PluginIndex &index);
	static BootState parseBootStateJson(const std::string &text);
	static std::string serializeBootStateJson(const BootState &state);
};

/* Qt version encoding/parsing and host-compatibility helpers shared across
 * validator, boot loader, store rollback, and Plugin Manager UI. */
bool parseQtVersionString(std::string_view text, uint32_t &encodedOut);
std::string formatQtVersion(uint32_t encoded);
bool isQtVersionCompatible(uint32_t pluginQt, uint32_t hostQt);
bool isRecordCompatibleWithHost(const UserPluginRecord &rec, uint32_t hostAbi, std::string_view hostQtVersion,
				std::string *reasonOut = nullptr);

/* Global process-level store helpers used by Android frontend hooks. */
bool isReservedBundledModule(std::string_view moduleName);
void setReservedBundledModulesForTest(std::set<std::string> names);
BootRecoveryResult prepareAndroidPluginBoot(bool alreadySafeMode, uint32_t hostAbi = kHostAbiVersion,
					    std::string_view hostQtVersion = {});
PluginIndex getAndroidFrozenBootIndex();
void markAndroidPluginLoadingModule(const std::string &moduleName);
void markAndroidPluginModuleVerified(const std::string &moduleName);
void markAndroidPluginModuleFailed(const std::string &moduleName);
void markAndroidPluginPostLoad();
void markAndroidPluginSceneInit();
void markAndroidPluginAppBackgrounded();
void markAndroidPluginAppForegrounded();
bool markAndroidPluginBootHealthy();
bool isAndroidPluginBootActive();
std::string consumeAndroidPluginRecoveryNotice();

} // namespace OBSAndroidPlugin
