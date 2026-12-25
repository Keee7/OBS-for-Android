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
	store.markPostLoadStage();
	store.markSceneInitStage();
	assert(store.markBootHealthy());
	assert(store.loadLkgIndex().plugins.at("alpha-filter").revision == "rev11111");

	// 3. Upgrade to rev2, simulate crash DURING loading alpha-filter -> auto-rollback to rev1!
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
	assert(store.loadActiveIndex().plugins.at("alpha-filter").revision == "rev11111");
	assert(store.markBootHealthy());
	// GC should have cleaned rev22222 after rev11111 became both active & LKG
	assert(!fs::exists(store.revisionDir("alpha-filter", "rev22222")));
	assert(fs::exists(store.revisionDir("alpha-filter", "rev11111")));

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
	store.markPostLoadStage();
	store.markSceneInitStage();
	// Crash in scene_init!

	auto boot5 = store.prepareBootBeforePluginLoad(false);
	assert(boot5.rolled_back_to_lkg);
	assert(store.loadActiveIndex().plugins.count("gamma-filter") == 0);
	assert(store.markBootHealthy());

	// 6. Backgrounded during boot -> MUST NOT trigger rollback or safe mode!
	store.prepareBootBeforePluginLoad(false);
	store.markLoadingModule("alpha-filter");
	store.markSceneInitStage();
	store.markAppBackgroundedDuringBoot();
	// Process reclaimed by Android LMK!

	auto boot6 = store.prepareBootBeforePluginLoad(false);
	assert(!boot6.force_safe_mode && !boot6.rolled_back_to_lkg && boot6.disabled_module.empty());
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

	// 8. Manual Safe Mode does not mutate active index
	auto boot9 = store.prepareBootBeforePluginLoad(true);
	assert(!boot9.force_safe_mode);

	// 9. Uninstall removes from active index; GC cleans after healthy boot
	assert(store.uninstallPlugin("alpha-filter"));
	assert(store.loadActiveIndex().plugins.count("alpha-filter") == 0);
	assert(fs::exists(store.revisionDir("alpha-filter", "rev11111"))); // still kept for LKG until next healthy boot

	std::cout << "PASS: OBSAndroidPluginStore lifecycle & crash recovery tests\n";
}

static void testValidatorMatrix(const fs::path &fixturesDir)
{
	ValidationOptions opts;
	opts.host_abi_version = 1u;
	opts.host_ndk_major = 30u;
	opts.host_min_sdk = 29u;
	opts.host_libobs_api_ver = 0x21000000u;

	{
		auto res = validateStagedPackage(fixturesDir / "good", "pkgsha", opts);
		if (!res.ok) {
			std::cerr << "FAIL: expected good fixture to pass, got: " << res.error << "\n";
			std::exit(1);
		}
		assert(res.record.module == "good-plug");
		assert(res.elf_abi_version == 1u);
		assert(res.min_load_align >= 16384u);
	}

	const char *badCases[] = {
		"missing-note",
		"wrong-abi",
		"bad-align",
		"forbidden-qt",
		"forbidden-fe-sym",
		"extra-private-so",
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


def build_synthetic_so(clang: Path, src_text: str, out_so: Path, extra_flags: list[str], extra_includes: list[Path]):
    src = out_so.with_suffix(".c")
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
    for inc in extra_includes:
        cmd.append(f"-I{inc}")
    cmd.extend(extra_flags)
    cmd.extend(["-o", str(out_so), str(src)])
    res = subprocess.run(cmd, capture_output=True, text=True)
    if res.returncode != 0:
        raise RuntimeError(f"Compile {out_so.name} failed:\n{res.stderr}\n{res.stdout}")


def write_manifest(data_dir: Path, mod: str, abi_ver: int = 1, tier: str = "pure-c"):
    data_dir.mkdir(parents=True, exist_ok=True)
    (data_dir / "manifest.json").write_text(
        json.dumps({
            "id": f"org.test.{mod}",
            "name": mod,
            "display_name": mod,
            "version": "1.0.0",
            "android": {
                "arch": "arm64-v8a",
                "tier": tier,
                "abi_version": abi_ver,
                "ndk_major": 30,
                "min_sdk": 29,
            },
        }, indent=2),
        encoding="utf-8",
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tools-root", type=Path, default=REPO_ROOT.parent / "build-tools")
    parser.add_argument("--build-dir", type=Path, default=REPO_ROOT.parent / "build-tools/build-obs33-arm64-qt6120-review")
    parser.add_argument("--device", help="ADB serial to run arm64-v8a C++ Store+Validator tests on-device")
    args = parser.parse_args()

    # 1. Run ABI baseline verification
    subprocess.run([sys.executable, str(VERIFY_ABI_SCRIPT), "--build-dir", str(args.build_dir)], check=True)

    ndk_dir = find_ndk_dir(args.tools_root)
    host = "windows-x86_64" if os.name == "nt" else "linux-x86_64"
    bin_dir = ndk_dir / "toolchains/llvm/prebuilt" / host / "bin"
    ext = ".cmd" if os.name == "nt" else ""
    clang = bin_dir / ("aarch64-linux-android29-clang" + ext)
    clangxx = bin_dir / ("aarch64-linux-android29-clang++" + ext)

    deps_inc = []
    if (args.build_dir / "config").is_dir():
        deps_inc.append(args.build_dir / "config")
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

        # Build dummy Qt6 stub .so to produce a real DT_NEEDED libQt6Widgets_arm64-v8a.so
        qt_stub = tmp / "libQt6Widgets_arm64-v8a.so"
        build_synthetic_so(clang, "void fake_qt_sym(void) {}", qt_stub,
                           ["-Wl,-soname,libQt6Widgets_arm64-v8a.so"] + align_16k, deps_inc)
        qt_plug_src = good_src + "\nextern void fake_qt_sym(void); void use_qt(void) { fake_qt_sym(); }\n"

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
            if folder == "extra-private-so":
                (bdir / "libextra.so").write_bytes(b"\x7fELF")

        # Test pack-obsplugin.py on host: good must pass, bad ELF cases must fail
        out_pkg = tmp / "good-plug.obsplugin"
        subprocess.run([
            sys.executable, str(PACK_SCRIPT),
            "--binary", str(fixtures / "good/bin/arm64-v8a/good-plug.so"),
            "--data", str(fixtures / "good/data"),
            "--output", str(out_pkg),
            "--contract", str(ABI_CONTRACT),
        ], check=True)

        for bad_folder, mod in (
            ("missing-note", "missing-note"),
            ("wrong-abi", "wrong-abi"),
            ("bad-align", "bad-align"),
            ("forbidden-qt", "forbidden-qt"),
            ("forbidden-fe-sym", "forbidden-fe-sym"),
        ):
            r = subprocess.run([
                sys.executable, str(PACK_SCRIPT),
                "--binary", str(fixtures / bad_folder / "bin/arm64-v8a" / f"{mod}.so"),
                "--data", str(fixtures / bad_folder / "data"),
                "--output", str(tmp / f"{mod}.obsplugin"),
                "--contract", str(ABI_CONTRACT),
            ], capture_output=True, text=True)
            if r.returncode == 0:
                raise AssertionError(f"pack-obsplugin.py unexpectedly accepted bad fixture '{bad_folder}'")
        print("PASS: pack-obsplugin.py host accept/reject matrix passed")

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
            res = subprocess.run(cmd, capture_output=True, text=True)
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
                capture_output=True, text=True, check=True,
            )
            print(run_out.stdout.strip())
            subprocess.run(["adb", "-s", args.device, "shell", f"rm -rf {remote}"], check=True)


if __name__ == "__main__":
    main()
