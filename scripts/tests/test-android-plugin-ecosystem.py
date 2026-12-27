#!/usr/bin/env python3
"""Unit & integration tests for OBS for Android v1 plugin ecosystem.

1. Host tests for pack-obsplugin.py & verify-android-plugin-abi.py:
   - Compiles synthetic arm64-v8a test plugins (valid, missing .note, wrong ABI,
     non-16KB aligned, forbidden Qt DT_NEEDED, forbidden obs_frontend_get_main_window)
     and verifies pack-obsplugin.py accepts only the valid pure-C binary.
2. Target-architecture C++ tests (when --device <serial> is passed):
   - Cross-compiles OBSAndroidPluginStore.cpp + OBSAndroidPluginValidator.cpp into
     a standalone arm64-v8a test binary and executes it on Android to verify:
     * module name validation & reserved module rejection
     * atomic index/LKG save/load & revision GC
     * loading-stage crash -> single-plugin LKG rollback & new-plugin auto-disable
     * late-stage crash -> full LKG rollback & repeated-failure Safe Mode trigger
     * backgrounded-during-boot -> zero false-positive rollback
     * 6-step static ELF validator accept/reject matrix on real arm64-v8a .so files
"""
import argparse
import json
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
ABI_CONTRACT = REPO_ROOT / "scripts/android-plugin-abi.json"
PACK_SCRIPT = REPO_ROOT / "scripts/pack-obsplugin.py"
VERIFY_ABI_SCRIPT = REPO_ROOT / "scripts/verify-android-plugin-abi.py"

CPP_TEST_HARNESS = r'''
#include <utility/OBSAndroidPluginStore.hpp>
#include <utility/OBSAndroidPluginValidator.hpp>

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

namespace fs = std::filesystem;
using namespace OBSAndroidPlugin;

static void writeText(const fs::path &p, const std::string &s)
{
	fs::create_directories(p.parent_path());
	std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
	assert(ofs.is_open());
	ofs << s;
}

static void testStoreLifecycle(const fs::path &baseDir)
{
	const fs::path root = baseDir / "store-test";
	fs::remove_all(root);
	Store store(root);
	assert(store.ensureLayout());

	// 1. Module name rules
	assert(Store::isValidModuleName("obs-shaderfilter"));
	assert(Store::isValidModuleName("sample_filter_1"));
	assert(!Store::isValidModuleName(""));
	assert(!Store::isValidModuleName(".hidden"));
	assert(!Store::isValidModuleName("com.author.plugin")); // dots forbidden
	assert(!Store::isValidModuleName("-badstart"));
	assert(!Store::isValidModuleName("a/b"));

	setReservedBundledModulesForTest({"obs-ffmpeg", "android-camera"});
	assert(isReservedBundledModule("obs-ffmpeg"));
	assert(!isReservedBundledModule("obs-shaderfilter"));

	// 2. Register rev1 & promote to LKG
	UserPluginRecord r1;
	r1.module = "alpha-filter";
	r1.id = "org.test.alpha";
	r1.display_name = "Alpha";
	r1.version = "1.0.0";
	r1.revision = "rev11111";
	r1.binary_sha256 = "1111";
	r1.enabled = true;
	writeText(store.binaryFile(r1.module, r1.revision), "elf-v1");
	assert(store.registerInstalledRevision(r1));
	assert(!store.hasRollbackRevision(r1.module));

	auto boot1 = store.prepareBootBeforePluginLoad(false);
	assert(!boot1.force_safe_mode && !boot1.rolled_back_to_lkg && boot1.disabled_module.empty());
	store.markLoadingModule(r1.module);
	store.markModuleLoadVerified(r1.module);
	store.markPostLoadStage();
	store.markSceneInitStage();
	assert(store.markBootHealthy());
	assert(store.loadLkgIndex().plugins.at("alpha-filter").revision == "rev11111");

	// 2b. P0-1 regression: upgrade to rev_fail whose obs_module_load() returns false ->
	// markBootHealthy() MUST NOT overwrite LKG with rev_fail and MUST NOT GC rev11111!
	UserPluginRecord rFail = r1;
	rFail.version = "2.0.0-bad";
	rFail.revision = "revfail2";
	writeText(store.binaryFile(rFail.module, rFail.revision), "elf-v2-fail");
	assert(store.registerInstalledRevision(rFail));
	assert(store.hasRollbackRevision(rFail.module));

	auto bootFail = store.prepareBootBeforePluginLoad(false);
	assert(!bootFail.force_safe_mode);
	store.markLoadingModule(rFail.module);
	store.markModuleLoadFailed(rFail.module);
	store.markPostLoadStage();
	store.markSceneInitStage();
	assert(store.markBootHealthy());
	assert(store.loadLkgIndex().plugins.at("alpha-filter").revision == "rev11111");
	assert(fs::exists(store.revisionDir("alpha-filter", "rev11111")));
	assert(store.hasRollbackRevision("alpha-filter"));
	assert(store.rollbackPluginToLkg("alpha-filter"));
	assert(store.loadActiveIndex().plugins.at("alpha-filter").revision == "rev11111");

	// 2c. P0-1b regression: successful upgrade rev11111 -> rev15000 preserves rev11111 in previous_revisions!
	UserPluginRecord r15 = r1;
	r15.version = "1.5.0";
	r15.revision = "rev15000";
	writeText(store.binaryFile(r15.module, r15.revision), "elf-v15");
	assert(store.registerInstalledRevision(r15));

	auto boot15 = store.prepareBootBeforePluginLoad(false);
	assert(!boot15.force_safe_mode);
	store.markLoadingModule("alpha-filter");
	store.markModuleLoadVerified("alpha-filter");
	store.markPostLoadStage();
	store.markSceneInitStage();

	// 2d. P0-1c regression: installing a brand-new revision DURING the 6s boot window MUST NOT
	// promote the never-loaded revision to LKG and MUST NOT GC it!
	UserPluginRecord rPending = r1;
	rPending.version = "1.6.0-pending";
	rPending.revision = "rev16000";
	writeText(store.binaryFile(rPending.module, rPending.revision), "elf-v16");
	assert(store.registerInstalledRevision(rPending));

	assert(store.markBootHealthy());
	assert(store.loadLkgIndex().plugins.at("alpha-filter").revision == "rev15000");
	assert(store.loadLkgIndex().previous_revisions.at("alpha-filter").revision == "rev11111");
	assert(fs::exists(store.revisionDir("alpha-filter", "rev11111")));
	assert(fs::exists(store.revisionDir("alpha-filter", "rev16000"))); // pending active rev preserved!

	// Roll back active to rev15000 for subsequent crash tests
	assert(store.registerInstalledRevision(r15));
	// Also test manual rollback from healthy rev15000 back to previous rev11111
	assert(store.hasRollbackRevision("alpha-filter"));
	assert(store.rollbackTargetFor("alpha-filter")->revision == "rev11111");

	// 3. Upgrade to rev2, simulate crash DURING loading alpha-filter -> auto-rollback to LKG rev15000!
	UserPluginRecord r2 = r1;
	r2.version = "2.0.0";
	r2.revision = "rev22222";
	writeText(store.binaryFile(r2.module, r2.revision), "elf-v2");
	assert(store.registerInstalledRevision(r2));
	assert(store.hasRollbackRevision(r2.module));

	auto boot2 = store.prepareBootBeforePluginLoad(false);
	assert(!boot2.force_safe_mode);
	store.markLoadingModule("alpha-filter");
	// Simulate crash here (never reaches healthy)

	auto boot3 = store.prepareBootBeforePluginLoad(false);
	assert(boot3.rolled_back_module == "alpha-filter");
	assert(!boot3.force_safe_mode);
	assert(store.loadActiveIndex().plugins.at("alpha-filter").revision == "rev15000");
	store.markLoadingModule("alpha-filter");
	store.markModuleLoadVerified("alpha-filter");
	store.markPostLoadStage();
	store.markSceneInitStage();
	assert(store.markBootHealthy());
	// GC should have cleaned crashed rev22222 while keeping rev15000 (LKG) and rev11111 (previous)
	assert(!fs::exists(store.revisionDir("alpha-filter", "rev22222")));
	assert(fs::exists(store.revisionDir("alpha-filter", "rev15000")));
	assert(fs::exists(store.revisionDir("alpha-filter", "rev11111")));

	// 3b. P1 regression: upgrading or manually rolling back a disabled plugin MUST preserve enabled=false!
	assert(store.setPluginEnabled("alpha-filter", false));
	assert(!store.loadActiveIndex().plugins.at("alpha-filter").enabled);
	UserPluginRecord r16 = r1;
	r16.version = "1.6.0";
	r16.revision = "rev16161";
	r16.enabled = true; // validator default; store must preserve existing disabled state
	writeText(store.binaryFile(r16.module, r16.revision), "elf-v16");
	assert(store.registerInstalledRevision(r16));
	assert(store.loadActiveIndex().plugins.at("alpha-filter").revision == "rev16161");
	assert(!store.loadActiveIndex().plugins.at("alpha-filter").enabled);
	// Manual rollback from disabled rev16161 back to LKG rev15000 must ALSO stay disabled!
	assert(store.rollbackPluginToLkg("alpha-filter"));
	assert(store.loadActiveIndex().plugins.at("alpha-filter").revision == "rev15000");
	assert(!store.loadActiveIndex().plugins.at("alpha-filter").enabled);
	assert(store.setPluginEnabled("alpha-filter", true));

	// 4. Install brand-new plugin beta-filter, crash during loading -> auto-disabled (alpha stays enabled)
	UserPluginRecord b1;
	b1.module = "beta-filter";
	b1.id = "org.test.beta";
	b1.display_name = "Beta";
	b1.version = "1.0.0";
	b1.revision = "revb1111";
	b1.enabled = true;
	writeText(store.binaryFile(b1.module, b1.revision), "elf-beta");
	assert(store.registerInstalledRevision(b1));

	store.prepareBootBeforePluginLoad(false);
	store.markLoadingModule("beta-filter");
	// Crash!

	auto boot4 = store.prepareBootBeforePluginLoad(false);
	assert(boot4.disabled_module == "beta-filter");
	assert(!store.loadActiveIndex().plugins.at("beta-filter").enabled);
	assert(store.loadActiveIndex().plugins.at("alpha-filter").enabled);
	store.markLoadingModule("alpha-filter");
	store.markModuleLoadVerified("alpha-filter");
	store.markPostLoadStage();
	store.markSceneInitStage();
	assert(store.markBootHealthy());

	// 5. Late startup crash (scene_init) after index change -> full rollback to LKG
	UserPluginRecord g1 = b1;
	g1.module = "gamma-filter";
	g1.revision = "revg1111";
	g1.enabled = true;
	writeText(store.binaryFile(g1.module, g1.revision), "elf-gamma");
	assert(store.registerInstalledRevision(g1));

	store.prepareBootBeforePluginLoad(false);
	store.markLoadingModule("gamma-filter");
	store.markModuleLoadVerified("gamma-filter");
	store.markPostLoadStage();
	store.markSceneInitStage();
	// Crash in scene_init!

	auto boot5 = store.prepareBootBeforePluginLoad(false);
	assert(boot5.rolled_back_to_lkg);
	assert(store.loadActiveIndex().plugins.count("gamma-filter") == 0);
	store.markLoadingModule("alpha-filter");
	store.markModuleLoadVerified("alpha-filter");
	store.markPostLoadStage();
	store.markSceneInitStage();
	assert(store.markBootHealthy());

	// 6. Backgrounded during boot + foreground resume -> MUST NOT trigger rollback, and healthy works on resume!
	store.prepareBootBeforePluginLoad(false);
	store.markLoadingModule("alpha-filter");
	store.markModuleLoadVerified("alpha-filter");
	store.markSceneInitStage();
	store.markAppBackgroundedDuringBoot();
	// Process reclaimed by Android LMK!

	auto boot6 = store.prepareBootBeforePluginLoad(false);
	assert(!boot6.force_safe_mode && !boot6.rolled_back_to_lkg && boot6.disabled_module.empty());
	store.markLoadingModule("alpha-filter");
	store.markModuleLoadVerified("alpha-filter");
	store.markSceneInitStage();
	store.markAppBackgroundedDuringBoot();
	store.markAppForegroundedDuringBoot();
	assert(!store.loadBootState().backgrounded_during_boot);
	assert(store.markBootHealthy());

	// 7. Repeated late crashes on LKG -> force Safe Mode!
	store.prepareBootBeforePluginLoad(false);
	store.markSceneInitStage();
	// Crash #1 on LKG
	auto boot7 = store.prepareBootBeforePluginLoad(false);
	assert(!boot7.force_safe_mode); // 1st failure retries once
	store.markSceneInitStage();
	// Crash #2 on LKG -> must enter Safe Mode!
	auto boot8 = store.prepareBootBeforePluginLoad(false);
	assert(boot8.force_safe_mode);

	// 8. P0-1d regression: Safe Mode MUST NOT promote any pending plugin to LKG!
	UserPluginRecord s1 = r1;
	s1.version = "9.9.9-safe-unverified";
	s1.revision = "rev99999";
	writeText(store.binaryFile(s1.module, s1.revision), "elf-v999");
	assert(store.registerInstalledRevision(s1));
	auto boot9 = store.prepareBootBeforePluginLoad(true);
	assert(!boot9.force_safe_mode);
	assert(!store.markBootHealthy());
	assert(store.loadLkgIndex().plugins.at("alpha-filter").revision == "rev15000");

	// 9. Uninstall removes from active index; LKG rev stays on disk until next healthy boot
	assert(store.uninstallPlugin("alpha-filter"));
	assert(store.loadActiveIndex().plugins.count("alpha-filter") == 0);
	assert(fs::exists(store.revisionDir("alpha-filter", "rev15000")));

	std::cout << "PASS: OBSAndroidPluginStore lifecycle & crash recovery tests\n";
}

static void testValidatorMatrix(const fs::path &fixturesDir)
{
	ValidationOptions opts;
	opts.host_abi_version = 1u;
	opts.host_ndk_major = 30u;
	opts.host_min_sdk = 29u;
	opts.host_libobs_api_ver = 0x21000000u;
	opts.host_qt_version = (6u << 16) | (12u << 8) | 1u;

	HostSymbolManifest manifest;
	const std::string manifestText =
		"# obs-android-host-symbols v1 qt=6.12.1\n"
		"@liblibobs.so\n"
		"obs_get_version\n"
		"@libobs-frontend-api.so\n"
		"obs_frontend_add_dock_by_id\n"
		"obs_frontend_get_main_window\n"
		"obs_frontend_is_safe_mode_enabled\n"
		"@libQt6Widgets_arm64-v8a.so\n"
		"_ZN18QAbstractItemModel14QPrivateSignalC1Ev\n"
		"_ZN9QtPrivate15QSlotObjectBaseD1Ev\n"
		"fake_qt_public_sym\n";
	assert(parseHostSymbolManifest(manifestText, manifest));
	opts.host_symbols = &manifest;

	{
		auto res = validateStagedPackage(fixturesDir / "good", "pkgsha", opts);
		if (!res.ok) {
			std::cerr << "FAIL: expected good fixture to pass, got: " << res.error << "\n";
			std::exit(1);
		}
		assert(res.record.module == "good-plug");
		assert(res.elf_abi_version == 1u);
		assert(res.elf_qt_version == 0u);
		assert(res.record.tier == "pure-c");
		assert(res.record.qt_version.empty());
		assert(res.min_load_align >= 16384u);
		assert(!res.record.content_sha256.empty());

		// P0-2 regression: identical .so with modified data/ resource MUST produce a different revision!
		auto res2 = validateStagedPackage(fixturesDir / "good-res-updated", "pkgsha2", opts);
		if (!res2.ok) {
			std::cerr << "FAIL: expected good-res-updated fixture to pass, got: " << res2.error << "\n";
			std::exit(1);
		}
		assert(res2.record.binary_sha256 == res.record.binary_sha256);
		assert(res2.record.content_sha256 != res.record.content_sha256);
		assert(res2.record.revision != res.record.revision);
		std::cout << "  OK resource-only upgrade produced distinct rev: "
			  << res.record.revision << " -> " << res2.record.revision << "\n";
	}

	{
		// v2 qt-ui C++ fixture: 6.12.0 plugin must stay compatible with 6.12.1 host (same major.minor series)
		auto resQt = validateStagedPackage(fixturesDir / "good-qt-cpp", "pkgsha-qt", opts);
		if (!resQt.ok) {
			std::cerr << "FAIL: expected good-qt-cpp fixture to pass, got: " << resQt.error << "\n";
			std::exit(1);
		}
		assert(resQt.record.tier == "qt-ui");
		assert(resQt.record.qt_version == "6.12.0");
		assert(resQt.elf_tier == 2u);
		assert(resQt.elf_qt_version == ((6u << 16) | (12u << 8) | 0u));
		std::cout << "  OK good-qt-cpp (6.12.0) passed on 6.12.1 host (same major.minor + static manifest)\n";

		// Host upgrade compatibility check: 6.12.0 qt-ui compatible with 6.12.1, paused on 6.13.0 host
		std::string reason;
		assert(isRecordCompatibleWithHost(resQt.record, 1u, "6.12.0", &reason));
		assert(isRecordCompatibleWithHost(resQt.record, 1u, "6.12.1", &reason));
		assert(!isRecordCompatibleWithHost(resQt.record, 1u, "6.13.0", &reason));
		assert(reason.find("6.12") != std::string::npos);

		// Incompatible rollback target must NOT be offered after host Qt minor upgrade
		fs::path qtStoreRoot = fixturesDir.parent_path() / "qt_upgrade_store";
		fs::remove_all(qtStoreRoot);
		Store qtStore(qtStoreRoot);
		assert(qtStore.ensureLayout());
		UserPluginRecord rOld = resQt.record;
		rOld.revision = "oldrev1111111111";
		fs::create_directories(qtStore.binaryDir(rOld.module, rOld.revision));
		std::ofstream(qtStore.binaryFile(rOld.module, rOld.revision)) << "ELF";
		PluginIndex lkg;
		lkg.plugins[rOld.module] = rOld;
		assert(qtStore.saveLkgIndexAtomic(lkg));
		UserPluginRecord rNew = resQt.record;
		rNew.revision = "newrev2222222222";
		assert(qtStore.registerInstalledRevision(rNew));
		assert(qtStore.rollbackTargetFor(rNew.module, 1u, "6.12.0").has_value());
		assert(qtStore.rollbackTargetFor(rNew.module, 1u, "6.12.1").has_value());
		assert(!qtStore.rollbackTargetFor(rNew.module, 1u, "6.13.0").has_value());
		assert(!qtStore.rollbackPluginToLkg(rNew.module, 1u, "6.13.0"));

		// Automatic Loading-stage crash recovery MUST roll back qt-ui to compatible LKG rev
		fs::create_directories(qtStore.binaryDir(rNew.module, rNew.revision));
		std::ofstream(qtStore.binaryFile(rNew.module, rNew.revision)) << "ELF-NEW";
		auto qtBoot1 = qtStore.prepareBootBeforePluginLoad(false, 1u, "6.12.1");
		assert(!qtBoot1.force_safe_mode);
		qtStore.markLoadingModule(rNew.module);
		// Simulate crash during qt-ui Loading
		auto qtBoot2 = qtStore.prepareBootBeforePluginLoad(false, 1u, "6.12.1");
		assert(qtBoot2.rolled_back_module == rNew.module);
		assert(qtBoot2.disabled_module.empty());
		assert(qtStore.loadActiveIndex().plugins.at(rNew.module).revision == rOld.revision);
		assert(qtStore.loadActiveIndex().plugins.at(rNew.module).enabled);

		// On an incompatible host Qt minor version (6.13.0), crash recovery MUST NOT roll back
		// to an incompatible 6.12.0 LKG target; it must disable the crashing module instead.
		assert(qtStore.registerInstalledRevision(rNew));
		auto qtBoot3 = qtStore.prepareBootBeforePluginLoad(false, 1u, "6.13.0");
		assert(!qtBoot3.force_safe_mode);
		qtStore.markLoadingModule(rNew.module);
		auto qtBoot4 = qtStore.prepareBootBeforePluginLoad(false, 1u, "6.13.0");
		assert(qtBoot4.rolled_back_module.empty());
		assert(qtBoot4.disabled_module == rNew.module);
		assert(!qtStore.loadActiveIndex().plugins.at(rNew.module).enabled);
		std::cout << "  OK host Qt minor upgrade pauses incompatible qt-ui while patch upgrade & auto-rollback stay compatible\n";
	}

	const char *badCases[] = {
		"missing-note",
		"wrong-abi",
		"bad-align",
		"forbidden-qt",
		"forbidden-fe-sym",
		"extra-private-so",
		"bad-manifest-types",
		"bad-qt-version",
		"bad-qt-private-api",
		"bad-qt-custom-dock",
		"bad-qt-missing-sym",
	};
	for (const char *name : badCases) {
		auto res = validateStagedPackage(fixturesDir / name, "pkgsha", opts);
		if (res.ok) {
			std::cerr << "FAIL: expected bad fixture '" << name << "' to be rejected!\n";
			std::exit(1);
		}
		std::cout << "  OK rejected [" << name << "]: " << res.error << "\n";
	}
	std::cout << "PASS: OBSAndroidPluginValidator 6-step static validation tests\n";
}

int main(int argc, char **argv)
{
	assert(argc >= 3);
	testStoreLifecycle(fs::path(argv[1]));
	testValidatorMatrix(fs::path(argv[2]));
	return 0;
}
'''


def find_ndk_dir(tools_root: Path) -> Path:
    for cand in (
        tools_root / "ndk/android-ndk-r30",
        tools_root / "android-ndk-r30",
    ):
        if (cand / "source.properties").is_file():
            return cand
    raise FileNotFoundError(f"NDK r30 not found under {tools_root}")


def build_synthetic_so(clang: Path, src_text: str, out_so: Path, extra_flags: list[str], extra_includes: list[Path], cpp: bool = False):
    src = out_so.with_suffix(".cpp" if cpp else ".c")
    src.write_text(src_text, encoding="utf-8")
    cmd = [
        str(clang),
        "--target=aarch64-linux-android29",
        "-shared",
        "-fPIC",
        "-fvisibility=hidden",
        "-D__ANDROID__",
        f"-I{REPO_ROOT / 'obs-studio/libobs'}",
        f"-I{REPO_ROOT / 'obs-studio/frontend/api'}",
    ]
    if cpp:
        cmd.append("-std=c++20")
    for inc in extra_includes:
        cmd.append(f"-I{inc}")
    cmd.extend(extra_flags)
    cmd.extend(["-o", str(out_so), str(src)])
    res = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
    if res.returncode != 0:
        raise RuntimeError(f"Compile {out_so.name} failed:\n{res.stderr}\n{res.stdout}")


def write_manifest(data_dir: Path, mod: str, abi_ver: int = 1, tier: str = "pure-c", qt_version: str = ""):
    data_dir.mkdir(parents=True, exist_ok=True)
    android_obj = {
        "arch": "arm64-v8a",
        "tier": tier,
        "abi_version": abi_ver,
        "ndk_major": 30,
        "min_sdk": 29,
    }
    if qt_version:
        android_obj["qt_version"] = qt_version
    (data_dir / "manifest.json").write_text(
        json.dumps({
            "id": f"org.test.{mod}",
            "name": mod,
            "display_name": mod,
            "version": "1.0.0",
            "android": android_obj,
        }, indent=2),
        encoding="utf-8",
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tools-root", type=Path, default=REPO_ROOT.parent / "build-tools")
    parser.add_argument("--ndk-dir", type=Path, help="Optional explicit Android NDK directory")
    parser.add_argument("--deps-include-dir", type=Path, help="Optional android-deps include dir containing simde/")
    parser.add_argument("--build-dir", type=Path, default=REPO_ROOT.parent / "build-tools/build-obs33-arm64-qt6121")
    parser.add_argument("--skip-abi-check", action="store_true", help="Skip running verify-android-plugin-abi.py (when already run separately)")
    parser.add_argument("--device", help="ADB serial to run arm64-v8a C++ Store+Validator tests on-device")
    args = parser.parse_args()

    # 1. Run ABI baseline verification unless caller already ran it (e.g. with --apk).
    if not args.skip_abi_check:
        abi_cmd = [sys.executable, str(VERIFY_ABI_SCRIPT), "--build-dir", str(args.build_dir)]
        if args.ndk_dir:
            abi_cmd.extend(["--ndk-dir", str(args.ndk_dir)])
        if args.deps_include_dir:
            abi_cmd.extend(["--deps-include-dir", str(args.deps_include_dir)])
        subprocess.run(abi_cmd, check=True)

    ndk_dir = args.ndk_dir if (args.ndk_dir and args.ndk_dir.is_dir()) else find_ndk_dir(args.tools_root)
    host = "windows-x86_64" if os.name == "nt" else "linux-x86_64"
    bin_dir = ndk_dir / "toolchains/llvm/prebuilt" / host / "bin"
    ext = ".cmd" if os.name == "nt" else ""
    clang = bin_dir / ("aarch64-linux-android29-clang" + ext)
    clangxx = bin_dir / ("aarch64-linux-android29-clang++" + ext)

    deps_inc = []
    if (args.build_dir / "config").is_dir():
        deps_inc.append(args.build_dir / "config")
    if args.deps_include_dir and (args.deps_include_dir / "simde").is_dir():
        deps_inc.append(args.deps_include_dir)
    else:
        for cand in sorted(args.tools_root.glob("android-deps*/arm64-v8a/include")):
            if (cand / "simde").is_dir():
                deps_inc.append(cand)
                break

    libobs_dir = args.build_dir / "libobs"
    fe_dir = args.build_dir / "frontend/api"
    link_obs = [
        f"-L{libobs_dir}", "-llibobs",
        f"-L{fe_dir}", "-lobs-frontend-api",
    ]
    align_16k = ["-Wl,-z,max-page-size=16384", "-Wl,--exclude-libs,ALL"]

    good_src = r'''
#include <obs-module.h>
#include <obs-frontend-api.h>
#include <obs-android-plugin-abi.h>
OBS_DECLARE_MODULE()
OBS_DECLARE_ANDROID_PLUGIN_ABI()
bool obs_module_load(void) { return obs_frontend_is_safe_mode_enabled() || true; }
'''
    no_note_src = r'''
#include <obs-module.h>
OBS_DECLARE_MODULE()
bool obs_module_load(void) { return true; }
'''
    wrong_abi_src = good_src.replace(
        "OBS_DECLARE_ANDROID_PLUGIN_ABI()",
        "#undef OBS_ANDROID_PLUGIN_ABI_VERSION\n#define OBS_ANDROID_PLUGIN_ABI_VERSION 99u\nOBS_DECLARE_ANDROID_PLUGIN_ABI()"
    )
    forbidden_fe_src = r'''
#include <obs-module.h>
#include <obs-frontend-api.h>
#include <obs-android-plugin-abi.h>
OBS_DECLARE_MODULE()
OBS_DECLARE_ANDROID_PLUGIN_ABI()
bool obs_module_load(void) { return obs_frontend_get_main_window() != 0; }
'''

    with tempfile.TemporaryDirectory(prefix="obs-plugin-test-") as tmp_str:
        tmp = Path(tmp_str)
        fixtures = tmp / "fixtures"

        # Build versioned Qt6 stub .so with both Qt_6 (including QtPrivate:: / QPrivateSignal)
        # and Qt_6_PRIVATE_API sections to exercise real ELF verneed validation.
        qt_ver_script = tmp / "qt6.map"
        qt_ver_script.write_text(
            "Qt_6 {\n"
            "  global:\n"
            "    fake_qt_sym;\n"
            "    fake_qt_public_sym;\n"
            "    fake_qt_missing_on_host;\n"
            "    _ZN9QtPrivate15QSlotObjectBaseD1Ev;\n"
            "    _ZN18QAbstractItemModel14QPrivateSignalC1Ev;\n"
            "};\n"
            "Qt_6_PRIVATE_API {\n"
            "  global:\n"
            "    fake_qt_private_api_sym;\n"
            "};\n",
            encoding="utf-8",
        )
        qt_stub = tmp / "libQt6Widgets_arm64-v8a.so"
        qt_stub_src = (
            '__attribute__((visibility("default"))) void fake_qt_sym(void) {}\n'
            '__attribute__((visibility("default"))) void fake_qt_public_sym(void) {}\n'
            '__attribute__((visibility("default"))) void fake_qt_missing_on_host(void) {}\n'
            '__attribute__((visibility("default"))) void _ZN9QtPrivate15QSlotObjectBaseD1Ev(void) {}\n'
            '__attribute__((visibility("default"))) void _ZN18QAbstractItemModel14QPrivateSignalC1Ev(void) {}\n'
            '__attribute__((visibility("default"))) void fake_qt_private_api_sym(void) {}\n'
        )
        build_synthetic_so(
            clang, qt_stub_src, qt_stub,
            ["-Wl,-soname,libQt6Widgets_arm64-v8a.so", f"-Wl,--version-script={qt_ver_script}"] + align_16k,
            deps_inc,
        )
        qt_plug_src = good_src + "\nextern void fake_qt_sym(void); void use_qt(void) { fake_qt_sym(); }\n"

        good_qt_cpp_src = r'''
#define QT_VERSION 0x060C00
#include <obs-android-plugin-abi.h>
#include <obs-module.h>
#include <obs-frontend-api.h>
extern "C" {
void fake_qt_public_sym(void);
void _ZN9QtPrivate15QSlotObjectBaseD1Ev(void);
void _ZN18QAbstractItemModel14QPrivateSignalC1Ev(void);
}
OBS_DECLARE_MODULE()
OBS_DECLARE_ANDROID_QT_PLUGIN_ABI()
bool obs_module_load(void) {
    fake_qt_public_sym();
    _ZN9QtPrivate15QSlotObjectBaseD1Ev();
    _ZN18QAbstractItemModel14QPrivateSignalC1Ev();
    return obs_frontend_get_main_window() != nullptr || obs_frontend_add_dock_by_id("t", "t", nullptr);
}
'''
        bad_qt_ver_src = good_qt_cpp_src.replace("0x060C00", "0x060D00")
        bad_qt_priv_src = good_qt_cpp_src + '\nextern "C" void fake_qt_private_api_sym(void);\nvoid use_priv() { fake_qt_private_api_sym(); }\n'
        bad_qt_custom_dock_src = good_qt_cpp_src.replace(
            'obs_frontend_add_dock_by_id("t", "t", nullptr)',
            'obs_frontend_add_custom_qdock("t", nullptr)'
        )
        bad_qt_missing_sym_src = good_qt_cpp_src + '\nextern "C" void fake_qt_missing_on_host(void);\nvoid use_miss() { fake_qt_missing_on_host(); }\n'

        link_qt_stub = [f"-L{tmp}", "-lQt6Widgets_arm64-v8a", "-Wl,--no-as-needed"]
        qt_cases = [
            ("good-qt-cpp", "good-qt-cpp", good_qt_cpp_src, align_16k + link_obs + link_qt_stub, "6.12.0"),
            ("bad-qt-version", "bad-qt-version", bad_qt_ver_src, align_16k + link_obs + link_qt_stub, "6.13.0"),
            ("bad-qt-private-api", "bad-qt-private-api", bad_qt_priv_src, align_16k + link_obs + link_qt_stub, "6.12.0"),
            ("bad-qt-custom-dock", "bad-qt-custom-dock", bad_qt_custom_dock_src, align_16k + link_obs + link_qt_stub, "6.12.0"),
            ("bad-qt-missing-sym", "bad-qt-missing-sym", bad_qt_missing_sym_src, align_16k + link_obs + link_qt_stub, "6.12.0"),
        ]
        for folder, mod, src, flags, qver in qt_cases:
            fdir = fixtures / folder
            bdir = fdir / "bin/arm64-v8a"
            bdir.mkdir(parents=True)
            build_synthetic_so(clangxx, src, bdir / f"{mod}.so", flags, deps_inc, cpp=True)
            write_manifest(fdir / "data", mod, abi_ver=1, tier="qt-ui", qt_version=qver)

        cases = [
            ("good", "good-plug", good_src, align_16k + link_obs, 1),
            ("missing-note", "missing-note", no_note_src, align_16k + link_obs, 1),
            ("wrong-abi", "wrong-abi", wrong_abi_src, align_16k + link_obs, 99),
            ("bad-align", "bad-align", good_src, ["-Wl,-z,max-page-size=4096", "-Wl,-z,common-page-size=4096"] + link_obs, 1),
            ("forbidden-qt", "forbidden-qt", qt_plug_src, align_16k + link_obs + [f"-L{tmp}", "-lQt6Widgets_arm64-v8a", "-Wl,--no-as-needed"], 1),
            ("forbidden-fe-sym", "forbidden-fe-sym", forbidden_fe_src, align_16k + link_obs, 1),
            ("extra-private-so", "extra-private-so", good_src, align_16k + link_obs, 1),
        ]

        for folder, mod, src, flags, abi_v in cases:
            fdir = fixtures / folder
            bdir = fdir / "bin/arm64-v8a"
            bdir.mkdir(parents=True)
            so = bdir / f"{mod}.so"
            build_synthetic_so(clang, src, so, flags, deps_inc)
            write_manifest(fdir / "data", mod, abi_ver=abi_v)
            if folder == "good":
                (fdir / "data/sample.effect").write_text("// shader v1\n", encoding="utf-8")
            if folder == "extra-private-so":
                (bdir / "libextra.so").write_bytes(b"\x7fELF")

        # P0-2 fixture: byte-identical .so as "good", only data/manifest.json & sample.effect changed
        res_upd = fixtures / "good-res-updated"
        (res_upd / "bin/arm64-v8a").mkdir(parents=True)
        (res_upd / "bin/arm64-v8a/good-plug.so").write_bytes(
            (fixtures / "good/bin/arm64-v8a/good-plug.so").read_bytes()
        )
        write_manifest(res_upd / "data", "good-plug", abi_ver=1)
        m_upd = json.loads((res_upd / "data/manifest.json").read_text(encoding="utf-8"))
        m_upd["version"] = "1.1.0"
        (res_upd / "data/manifest.json").write_text(json.dumps(m_upd, indent=2), encoding="utf-8")
        (res_upd / "data/sample.effect").write_text("// shader v2 updated\n", encoding="utf-8")

        # P1-3 fixture: malformed JSON field types (must not throw uncaught nlohmann::type_error)
        bad_types = fixtures / "bad-manifest-types"
        (bad_types / "bin/arm64-v8a").mkdir(parents=True)
        (bad_types / "bin/arm64-v8a/good-plug.so").write_bytes(
            (fixtures / "good/bin/arm64-v8a/good-plug.so").read_bytes()
        )
        (bad_types / "data").mkdir(parents=True)
        (bad_types / "data/manifest.json").write_text(
            json.dumps({
                "id": 12345,
                "display_name": ["not", "a", "string"],
                "urls": "not-an-object",
                "android": {
                    "arch": "arm64-v8a",
                    "tier": "pure-c",
                    "abi_version": "1",
                    "ndk_major": 30,
                    "min_sdk": 29,
                },
            }),
            encoding="utf-8",
        )

        # Test pack-obsplugin.py on host: good (pure-c + qt-ui C++) must pass, bad ELF cases must fail
        out_pkg = tmp / "good-plug.obsplugin"
        subprocess.run([
            sys.executable, str(PACK_SCRIPT),
            "--binary", str(fixtures / "good/bin/arm64-v8a/good-plug.so"),
            "--data", str(fixtures / "good/data"),
            "--output", str(out_pkg),
            "--contract", str(ABI_CONTRACT),
        ], check=True)

        host_sym_file = tmp / "host-symbols.txt"
        host_sym_file.write_text(
            "# obs-android-host-symbols v1 qt=6.12.1\n"
            "@liblibobs.so\nobs_get_version\n"
            "@libobs-frontend-api.so\nobs_frontend_add_dock_by_id\nobs_frontend_get_main_window\nobs_frontend_is_safe_mode_enabled\n"
            "@libQt6Widgets_arm64-v8a.so\n_ZN18QAbstractItemModel14QPrivateSignalC1Ev\n_ZN9QtPrivate15QSlotObjectBaseD1Ev\nfake_qt_public_sym\n",
            encoding="utf-8",
        )
        subprocess.run([
            sys.executable, str(PACK_SCRIPT),
            "--binary", str(fixtures / "good-qt-cpp/bin/arm64-v8a/good-qt-cpp.so"),
            "--data", str(fixtures / "good-qt-cpp/data"),
            "--output", str(tmp / "good-qt-cpp.obsplugin"),
            "--contract", str(ABI_CONTRACT),
            "--host-symbols", str(host_sym_file),
        ], check=True)

        for bad_folder, mod in (
            ("missing-note", "missing-note"),
            ("wrong-abi", "wrong-abi"),
            ("bad-align", "bad-align"),
            ("forbidden-qt", "forbidden-qt"),
            ("forbidden-fe-sym", "forbidden-fe-sym"),
            ("bad-qt-version", "bad-qt-version"),
            ("bad-qt-private-api", "bad-qt-private-api"),
            ("bad-qt-custom-dock", "bad-qt-custom-dock"),
            ("bad-qt-missing-sym", "bad-qt-missing-sym"),
        ):
            r = subprocess.run([
                sys.executable, str(PACK_SCRIPT),
                "--binary", str(fixtures / bad_folder / "bin/arm64-v8a" / f"{mod}.so"),
                "--data", str(fixtures / bad_folder / "data"),
                "--output", str(tmp / f"{mod}.obsplugin"),
                "--contract", str(ABI_CONTRACT),
                "--host-symbols", str(host_sym_file),
            ], capture_output=True, text=True, encoding="utf-8", errors="replace")
            if r.returncode == 0:
                raise AssertionError(f"pack-obsplugin.py unexpectedly accepted bad fixture '{bad_folder}'")
        print("PASS: pack-obsplugin.py host accept/reject matrix passed (pure-c + qt-ui)")

        # 2. If --device passed, compile & run real arm64-v8a C++ Store + Validator tests on device
        if args.device:
            harness_cpp = tmp / "test_main.cpp"
            harness_cpp.write_text(CPP_TEST_HARNESS, encoding="utf-8")
            test_bin = tmp / "obs_plugin_unit_test"
            nlohmann_inc = REPO_ROOT / "obs-studio/deps/nlohmann"
            if not (nlohmann_inc / "nlohmann/json.hpp").is_file():
                nlohmann_inc = args.tools_root / "sources/obs-websocket-deps/json/single_include"
            cmd = [
                str(clangxx),
                "--target=aarch64-linux-android29",
                "-std=c++20",
                "-DOBS_ANDROID_PLUGIN_STORE_STANDALONE",
                "-static-libstdc++",
                f"-I{REPO_ROOT / 'obs-studio/frontend'}",
                f"-I{nlohmann_inc}",
                str(harness_cpp),
                str(REPO_ROOT / "obs-studio/frontend/utility/OBSAndroidPluginStore.cpp"),
                str(REPO_ROOT / "obs-studio/frontend/utility/OBSAndroidPluginValidator.cpp"),
                "-o", str(test_bin),
            ]
            res = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
            if res.returncode != 0:
                raise RuntimeError(f"C++ unit test compile failed:\n{res.stderr}\n{res.stdout}")

            remote = "/data/local/tmp/obs_plugin_test"
            subprocess.run(["adb", "-s", args.device, "shell", f"rm -rf {remote} && mkdir -p {remote}"], check=True)
            subprocess.run(["adb", "-s", args.device, "push", str(test_bin), f"{remote}/obs_plugin_unit_test"], check=True)
            subprocess.run(["adb", "-s", args.device, "push", str(fixtures), f"{remote}/fixtures"], check=True)
            subprocess.run(["adb", "-s", args.device, "shell", f"chmod 755 {remote}/obs_plugin_unit_test"], check=True)
            run_out = subprocess.run(
                ["adb", "-s", args.device, "shell",
                 f"{remote}/obs_plugin_unit_test {remote}/work {remote}/fixtures"],
                capture_output=True, text=True, encoding="utf-8", errors="replace", check=True,
            )
            print(run_out.stdout.strip())
            subprocess.run(["adb", "-s", args.device, "shell", f"rm -rf {remote}"], check=True)


if __name__ == "__main__":
    main()
