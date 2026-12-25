/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include "OBSAndroidPluginStore.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace OBSAndroidPlugin {

struct StagedPluginValidation {
	bool ok = false;
	std::string error;
	UserPluginRecord record;
	std::filesystem::path staged_binary;
	std::filesystem::path staged_data_dir;
	uint64_t min_load_align = 0;
	std::vector<std::string> dt_needed;
	uint32_t elf_abi_version = 0;
	uint32_t elf_tier = 0;
	uint32_t elf_ndk_major = 0;
	uint32_t elf_min_sdk = 0;
	uint32_t elf_libobs_api_ver = 0;
};

struct ValidationOptions {
	uint32_t host_abi_version = kHostAbiVersion;
	uint32_t host_ndk_major = kHostNdkMajor;
	uint32_t host_min_sdk = kHostMinSdk;
	uint32_t host_libobs_api_ver = 0;
	/* Optional predicate checked for undefined obs_* / gs_* symbols against the
	 * live host libraries (e.g. dlsym(RTLD_DEFAULT, name) != nullptr). */
	std::function<bool(const std::string &)> host_symbol_exists;
};

/* Pure static 6-step validator for a staged .obsplugin directory.
 * Never executes or dlopens the candidate binary. */
StagedPluginValidation validateStagedPackage(const std::filesystem::path &stagingDir,
					     const std::string &packageSha256,
					     const ValidationOptions &options);

/* Compute lowercase hex SHA-256 of a file (standalone, no Qt/OpenSSL dependency). */
bool computeFileSha256(const std::filesystem::path &path, std::string &hexOut);

} // namespace OBSAndroidPlugin
