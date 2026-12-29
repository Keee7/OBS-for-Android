#!/usr/bin/env python3
"""Build and run the 48-case arm64-v8a Qt 6.12.1 OBSAndroidScrollCache suite on an Android device.

Compiles the production OBSAndroidScrollCache.cpp together with the standalone
Qt Widgets offscreen harness using Android NDK r30 (`-Wall -Wextra -Werror`) and
executes it under ART (`app_process64`) with Qt's `offscreen` QPA plugin.
"""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

REPO_ROOT = Path(__file__).resolve().parents[2]
TEST_DIR = Path(__file__).resolve().parent / "android-scroll-cache"
PROD_DIR = REPO_ROOT / "obs-studio" / "frontend" / "utility"
REMOTE_DIR = "/data/local/tmp/obs_scroll_cache_test"


def find_single(parent: Path, pattern: str, label: str) -> Path:
    matches = sorted(parent.glob(pattern))
    if not matches:
        raise FileNotFoundError(f"Could not locate {label} matching {parent / pattern}")
    return matches[-1]


def find_ndk_clangxx(ndk_root: Path) -> Path:
    host_tag = "windows-x86_64" if os.name == "nt" else "linux-x86_64"
    suffix = ".cmd" if os.name == "nt" else ""
    clangxx = ndk_root / "toolchains" / "llvm" / "prebuilt" / host_tag / "bin" / f"aarch64-linux-android29-clang++{suffix}"
    if not clangxx.is_file():
        raise FileNotFoundError(f"NDK clang++ not found: {clangxx}")
    return clangxx


def find_ndk_libcxx_shared(ndk_root: Path) -> Path:
    host_tag = "windows-x86_64" if os.name == "nt" else "linux-x86_64"
    lib = (
        ndk_root
        / "toolchains"
        / "llvm"
        / "prebuilt"
        / host_tag
        / "sysroot"
        / "usr"
        / "lib"
        / "aarch64-linux-android"
        / "libc++_shared.so"
    )
    if not lib.is_file():
        raise FileNotFoundError(f"libc++_shared.so not found: {lib}")
    return lib


def adb_cmd(serial: str | None, *args: str) -> list[str]:
    cmd = ["adb"]
    if serial:
        cmd.extend(["-s", serial])
    cmd.extend(args)
    return cmd


def run(cmd: list[str], *, env: dict[str, str] | None = None, check: bool = True) -> subprocess.CompletedProcess[str]:
    return subprocess.run(cmd, env=env, check=check, text=True, capture_output=True)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--tools-root",
        type=Path,
        default=REPO_ROOT.parent / "build-tools",
        help="Path to OBS Android build-tools root (default: ../build-tools)",
    )
    parser.add_argument("--ndk", type=Path, default=None, help="Android NDK root (default: <tools-root>/ndk/android-ndk-r30)")
    parser.add_argument(
        "--qt-android",
        type=Path,
        default=None,
        help="Qt arm64-v8a root (default: <tools-root>/Qt/6.12.1/android_arm64_v8a)",
    )
    parser.add_argument("--jdk", type=Path, default=None, help="JDK 17 root (default: <tools-root>/jdk-17.0.12)")
    parser.add_argument("--sdk", type=Path, default=None, help="Android SDK root (default: <tools-root>/android-sdk)")
    parser.add_argument("--serial", default=None, help="adb device serial (optional if only one device connected)")
    parser.add_argument("--compile-only", action="store_true", help="Compile .so and .dex only; skip adb execution")
    args = parser.parse_args()

    tools_root = args.tools_root.resolve()
    ndk_root = (args.ndk or (tools_root / "ndk" / "android-ndk-r30")).resolve()
    qt_root = (args.qt_android or (tools_root / "Qt" / "6.12.1" / "android_arm64_v8a")).resolve()
    jdk_root = (args.jdk or (tools_root / "jdk-17.0.12")).resolve()
    sdk_root = (args.sdk or (tools_root / "android-sdk")).resolve()

    clangxx = find_ndk_clangxx(ndk_root)
    libcxx = find_ndk_libcxx_shared(ndk_root)
    javac = jdk_root / "bin" / ("javac.exe" if os.name == "nt" else "javac")
    build_tools_dir = find_single(sdk_root / "build-tools", "*", "Android SDK build-tools")
    d8 = build_tools_dir / ("d8.bat" if os.name == "nt" else "d8")
    qt_inc = qt_root / "include"
    qt_lib = qt_root / "lib"
    qt_jar = qt_root / "jar" / "Qt6Android.jar"
    qt_plugins_platforms = qt_root / "plugins" / "platforms"
    offscreen_so = qt_plugins_platforms / "libplugins_platforms_qoffscreen_arm64-v8a.so"

    for required in (
        javac,
        d8,
        qt_inc / "QtWidgets",
        qt_lib / "libQt6Widgets_arm64-v8a.so",
        qt_jar,
        offscreen_so,
        PROD_DIR / "OBSAndroidScrollCache.cpp",
        TEST_DIR / "test_scroll_cache_android.cpp",
        TEST_DIR / "ScrollCacheTestRunner.java",
    ):
        if not required.exists():
            raise FileNotFoundError(f"Required input missing: {required}")

    env = os.environ.copy()
    env["JAVA_HOME"] = str(jdk_root)
    env["PATH"] = f"{jdk_root / 'bin'}{os.pathsep}{env.get('PATH', '')}"

    with tempfile.TemporaryDirectory(prefix="obs-scroll-cache-test-") as tmp_str:
        tmp = Path(tmp_str)
        test_so = tmp / "libscroll_cache_test.so"
        classes_dir = tmp / "classes"
        classes_dir.mkdir()
        dex_out = tmp / "dex"
        dex_out.mkdir()

        compile_cmd = [
            str(clangxx),
            "-std=c++17",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-shared",
            "-fPIC",
            "-DQT_NO_DEBUG",
            "-DQT_WIDGETS_LIB",
            "-DQT_GUI_LIB",
            "-DQT_CORE_LIB",
            f"-I{PROD_DIR}",
            f"-I{qt_inc}",
            f"-I{qt_inc / 'QtCore'}",
            f"-I{qt_inc / 'QtGui'}",
            f"-I{qt_inc / 'QtWidgets'}",
            str(PROD_DIR / "OBSAndroidScrollCache.cpp"),
            str(TEST_DIR / "test_scroll_cache_android.cpp"),
            f"-L{qt_lib}",
            "-lQt6Widgets_arm64-v8a",
            "-lQt6Gui_arm64-v8a",
            "-lQt6Core_arm64-v8a",
            "-llog",
            "-nostdlib++",
            str(libcxx),
            "-o",
            str(test_so),
        ]
        res = run(compile_cmd, env=env, check=False)
        if res.returncode != 0:
            sys.stderr.write(res.stdout)
            sys.stderr.write(res.stderr)
            print("FAIL: NDK compilation failed", file=sys.stderr)
            return res.returncode
        print(f"OK: compiled {test_so.name} with -Wall -Wextra -Werror")

        res = run(
            [str(javac), "-source", "17", "-target", "17", "-d", str(classes_dir), str(TEST_DIR / "ScrollCacheTestRunner.java")],
            env=env,
            check=False,
        )
        if res.returncode != 0:
            sys.stderr.write(res.stdout)
            sys.stderr.write(res.stderr)
            print("FAIL: javac failed", file=sys.stderr)
            return res.returncode

        android_jar = find_single(sdk_root / "platforms", "android-*/android.jar", "Android platform android.jar")
        res = run(
            [
                str(d8),
                "--min-api",
                "29",
                "--lib",
                str(android_jar),
                "--output",
                str(dex_out),
                str(classes_dir / "ScrollCacheTestRunner.class"),
                str(qt_jar),
            ],
            env=env,
            check=False,
        )
        if res.returncode != 0:
            sys.stderr.write(res.stdout)
            sys.stderr.write(res.stderr)
            print("FAIL: d8 failed", file=sys.stderr)
            return res.returncode
        classes_dex = dex_out / "classes.dex"
        if not classes_dex.is_file():
            raise FileNotFoundError(f"d8 did not produce {classes_dex}")
        print("OK: compiled ScrollCacheTestRunner classes.dex")

        if args.compile_only:
            return 0

        try:
            run(adb_cmd(args.serial, "shell", f"rm -rf {REMOTE_DIR} && mkdir -p {REMOTE_DIR}/libs"))
            files_to_push = [
                (libcxx, f"{REMOTE_DIR}/libs/libc++_shared.so"),
                (qt_lib / "libQt6Core_arm64-v8a.so", f"{REMOTE_DIR}/libs/libQt6Core_arm64-v8a.so"),
                (qt_lib / "libQt6Gui_arm64-v8a.so", f"{REMOTE_DIR}/libs/libQt6Gui_arm64-v8a.so"),
                (qt_lib / "libQt6Widgets_arm64-v8a.so", f"{REMOTE_DIR}/libs/libQt6Widgets_arm64-v8a.so"),
                (offscreen_so, f"{REMOTE_DIR}/libs/libplugins_platforms_qoffscreen_arm64-v8a.so"),
                (test_so, f"{REMOTE_DIR}/libscroll_cache_test.so"),
                (classes_dex, f"{REMOTE_DIR}/classes.dex"),
            ]
            for local_path, remote_path in files_to_push:
                run(adb_cmd(args.serial, "push", str(local_path), remote_path))

            shell_cmd = (
                f"chmod 444 {REMOTE_DIR}/classes.dex && "
                f"LD_LIBRARY_PATH={REMOTE_DIR}/libs "
                f"QT_QPA_PLATFORM=offscreen "
                f"QT_PLUGIN_PATH={REMOTE_DIR}/libs "
                f"QT_QPA_FONTDIR=/system/fonts "
                f"CLASSPATH={REMOTE_DIR}/classes.dex "
                f"app_process64 /system/bin ScrollCacheTestRunner {REMOTE_DIR}/libs {REMOTE_DIR}/libscroll_cache_test.so"
            )
            exec_res = run(adb_cmd(args.serial, "shell", shell_cmd), check=False)
            sys.stdout.write(exec_res.stdout)
            if exec_res.stderr:
                sys.stderr.write(exec_res.stderr)
            if exec_res.returncode != 0 or "ALL_48_SCROLL_CACHE_TESTS_PASSED" not in exec_res.stdout:
                print(f"FAIL: device ScrollCache suite exited with rc={exec_res.returncode}", file=sys.stderr)
                return exec_res.returncode or 1
            print("PASS: 48/48 OBSAndroidScrollCache Qt 6.12.1 arm64-v8a tests passed")
            return 0
        finally:
            subprocess.run(
                adb_cmd(args.serial, "shell", f"rm -rf {REMOTE_DIR}"),
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                check=False,
            )


if __name__ == "__main__":
    raise SystemExit(main())
