/******************************************************************************
    Copyright (C) 2026 OBS for Android port contributors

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

#include "PluginManager.hpp"
#include "PluginModuleLoader.hpp"

#include <obs-android-plugin-abi.h>
#include <obs-module.h>
#include <util/base.h>
#include <utility/OBSAndroidPluginStore.hpp>

#include <QtGlobal>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <string>

namespace {

using State = OBS::PluginManager::State;

} // namespace

namespace OBS {

void PluginManager::reconcileAndroidUserPlugins_()
{
	const OBSAndroidPlugin::PluginIndex index = OBSAndroidPlugin::getAndroidFrozenBootIndex();
	modules_.erase(std::remove_if(modules_.begin(), modules_.end(),
				      [&index](const ModuleInfo &m) {
					      /* Prune uninstalled third-party plugins so they do not linger
					       * as phantom "Missing" rows after restart. */
					      return !OBSAndroidPlugin::isReservedBundledModule(m.module_name) &&
						     index.plugins.count(m.module_name) == 0;
				      }),
		       modules_.end());

	for (auto &m : modules_) {
		auto it = index.plugins.find(m.module_name);
		if (it != index.plugins.end()) {
			m.enabled = it->second.enabled;
			m.enabledAtLaunch = it->second.enabled;
			if (!it->second.version.empty())
				m.version = it->second.version;
			if (!it->second.display_name.empty())
				m.display_name = it->second.display_name;
			if (!it->second.id.empty())
				m.id = it->second.id;
		}
	}
}

State PluginManager::loadPlugins(bool /*usePortableMode*/)
{
	const char *root = std::getenv("OBS_ROOT_PATH");
	const char *bundle = std::getenv("OBS_ANDROID_BUNDLED_PLUGIN_DIR");
	if (!root || !*root || !bundle || !*bundle)
		return State::Failure;

	const std::string bundledData = std::string(root) + "/share/obs/obs-plugins/%module%";
	ModuleLoadInfo bundledInfo = {.path_info = {.binary = bundle, .data = bundledData.c_str()},
				      .type = OBS_MODULE_TYPE_PLUGIN,
				      .name = nullptr};

	// Core plugins are loaded first by libobs. Optional bundled plugins
	// take precedence over user plugins with the same module name.
	int failed = loadPluginsByInfo(bundledInfo, failedModules_);

	// Third-party user plugins live in isolated immutable revision directories
	// under $OBS_ROOT_PATH/user-plugins/store/<module>/<revision>/, frozen for
	// this boot session by prepareAndroidPluginBoot(). Loading them one by one
	// gives per-module crash attribution and post-init verification without
	// modifying upstream libobs.
	const std::filesystem::path userRoot = OBSAndroidPlugin::Store::defaultRootFromEnv();
	if (!userRoot.empty()) {
		OBSAndroidPlugin::Store store(userRoot);
		const OBSAndroidPlugin::PluginIndex index = OBSAndroidPlugin::getAndroidFrozenBootIndex();
		const uint32_t hostAbi = obs_android_host_plugin_abi_version();
		const std::string hostQtVersion = OBSAndroidPlugin::formatQtVersion(static_cast<uint32_t>(QT_VERSION));

		for (const auto &[moduleName, rec] : index.plugins) {
			if (!OBSAndroidPlugin::Store::isValidModuleName(moduleName) ||
			    OBSAndroidPlugin::isReservedBundledModule(moduleName)) {
				blog(LOG_WARNING, "[android] Skipping invalid or reserved user plugin '%s'",
				     moduleName.c_str());
				continue;
			}
			const std::filesystem::path binDir = store.binaryDir(moduleName, rec.revision);
			const std::filesystem::path binFile = store.binaryFile(moduleName, rec.revision);
			const std::filesystem::path dataDir = store.stableDataDir(moduleName, rec.revision);

			auto registerDisabledWithLibobs = [&](const std::string &modName) {
				obs_add_disabled_module(modName.c_str());
				if (std::filesystem::is_regular_file(binFile)) {
					/* Let libobs record a disabled module entry without calling dlopen()
					 * so PluginManager classifies it as Disabled instead of Missing. */
					const std::string binDirStr = binDir.string();
					const std::string dataDirStr = dataDir.string();
					ModuleLoadInfo disabledInfo = {
						.path_info = {.binary = binDirStr.c_str(), .data = dataDirStr.c_str()},
						.type = OBS_MODULE_TYPE_PLUGIN,
						.name = nullptr,
					};
					loadPluginsByInfo(disabledInfo, failedModules_);
				}
			};

			if (!rec.enabled) {
				registerDisabledWithLibobs(moduleName);
				continue;
			}
			std::string incompatReason;
			if (!OBSAndroidPlugin::isRecordCompatibleWithHost(rec, hostAbi, hostQtVersion, &incompatReason)) {
				/* Host upgrade (e.g. Qt minor/patch bump) made this plugin incompatible.
				 * Pause it cleanly without dlopen(), without tripping crash recovery / Safe Mode,
				 * and without deleting its files or user configuration. */
				blog(LOG_WARNING,
				     "[android] Pausing incompatible user plugin '%s' (tier='%s', abi=%u, qt='%s'; host abi=%u, qt='%s'): %s",
				     moduleName.c_str(), rec.tier.c_str(), rec.abi_version, rec.qt_version.c_str(),
				     hostAbi, hostQtVersion.c_str(), incompatReason.c_str());
				registerDisabledWithLibobs(moduleName);
				continue;
			}

			if (!std::filesystem::is_regular_file(binFile)) {
				blog(LOG_WARNING, "[android] Missing binary for user plugin '%s': %s",
				     moduleName.c_str(), binFile.string().c_str());
				if (rec.enabled)
					OBSAndroidPlugin::markAndroidPluginModuleFailed(moduleName);
				failedModules_.push_back(moduleName);
				++failed;
				continue;
			}

			const std::string binDirStr = binDir.string();
			const std::string dataDirStr = dataDir.string();
			ModuleLoadInfo userInfo = {
				.path_info = {.binary = binDirStr.c_str(), .data = dataDirStr.c_str()},
				.type = OBS_MODULE_TYPE_PLUGIN,
				.name = nullptr,
			};

			if (rec.enabled)
				OBSAndroidPlugin::markAndroidPluginLoadingModule(moduleName);
			const int loadFailed = loadPluginsByInfo(userInfo, failedModules_);
			failed += loadFailed;

			if (rec.enabled) {
				/* libobs does not increment fail_count when obs_module_load() returns false
				 * (OBS_MODULE_FAILED_TO_INITIALIZE). Verify that the module actually loaded
				 * cleanly before allowing it to be promoted to Last-Known-Good. */
				const std::string &modKey = moduleName;
				const bool disabledInManager = std::any_of(
					modules_.begin(), modules_.end(),
					[&modKey](const ModuleInfo &m) { return m.module_name == modKey && !m.enabled; });
				obs_module_t *loadedMod = obs_get_module(moduleName.c_str());
				if (loadedMod != nullptr && loadFailed == 0) {
					OBSAndroidPlugin::markAndroidPluginModuleVerified(moduleName);
				} else if (!disabledInManager) {
					blog(LOG_WARNING,
					     "[android] User plugin '%s' (rev=%s) failed to load or initialize; preserving prior LKG",
					     moduleName.c_str(), rec.revision.c_str());
					OBSAndroidPlugin::markAndroidPluginModuleFailed(moduleName);
					if (std::find(failedModules_.begin(), failedModules_.end(), moduleName) ==
					    failedModules_.end()) {
						failedModules_.push_back(moduleName);
						++failed;
					}
				}
			}
		}
		OBSAndroidPlugin::markAndroidPluginPostLoad();
	}

	for (const std::string &m : failedModules_)
		blog(LOG_WARNING, "[android] 插件装载失败 %s", m.c_str());

	return failed > 0 ? State::PartialFailure : State::Success;
}

State PluginManager::loadLegacyPlugins(bool /*usePortableMode*/)
{
	/* Android 没有"旧式插件目录布局"（$HOME/obs-studio/plugins/…），无需兼容。 */
	return State::Success;
}

} // namespace OBS
