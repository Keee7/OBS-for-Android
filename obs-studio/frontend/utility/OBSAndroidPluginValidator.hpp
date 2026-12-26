/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include "OBSAndroidPluginStore.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace OBSAndroidPlugin {

struct HostSymbolManifest {
	std::string qt_version;
	/* Map from library SONAME -> sorted exported symbol names. */
	std::map<std::string, std::vector<std::string>> libraries;

	bool empty() const { return libraries.empty(); }
	bool hasLibrary(const std::string &lib) const { return libraries.find(lib) != libraries.end(); }
	bool libraryHasSymbol(const std::string &lib, const std::string &sym) const;
};

/* Parse build-time generated host symbol manifest text (from APK assets or SDK). */
bool parseHostSymbolManifest(const std::string &text, HostSymbolManifest &out);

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
	uint32_t elf_qt_version = 0;
};

struct ValidationOptions {
	uint32_t host_abi_version = kHostAbiVersion;
	uint32_t host_ndk_major = kHostNdkMajor;
	uint32_t host_min_sdk = kHostMinSdk;
	uint32_t host_libobs_api_ver = 0;
	/* Encoded host Qt version ((major << 16) | (minor << 8) | patch), e.g. 0x060C00 for 6.12.0.
	 * When 0, tier=qt-ui packages are rejected. */
	uint32_t host_qt_version = 0;
	/* Optional static host symbol manifest (preferred over runtime dlsym probing). */
	const HostSymbolManifest *host_symbols = nullptr;
	/* Optional fallback predicate checked for undefined obs_* / gs_* symbols when
	 * host_symbols is null (used by standalone unit tests). */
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
