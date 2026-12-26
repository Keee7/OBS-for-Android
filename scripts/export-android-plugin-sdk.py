#!/usr/bin/env python3
"""Export the standalone OBS for Android Pure-C Plugin SDK (arm64-v8a)."""
import argparse
import json
import re
import shutil
import sys
import tarfile
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
CONTRACT_PATH = Path(__file__).with_name("android-plugin-abi.json")
PACK_SCRIPT = Path(__file__).with_name("pack-obsplugin.py")

OBS_SDK_CMAKE = r'''# OBS for Android Plugin SDK (v@SDK_VERSION@ · ABI v@ABI_VERSION@ · Qt @QT_VERSION@ · arm64-v8a)
include_guard(GLOBAL)

set(OBS_ANDROID_PLUGIN_SDK_VERSION "@SDK_VERSION@")
set(OBS_ANDROID_PLUGIN_SDK_ABI_VERSION @ABI_VERSION@)
set(OBS_ANDROID_PLUGIN_SDK_QT_VERSION "@QT_VERSION@")
set(OBS_ANDROID_PLUGIN_SDK_NDK_MAJOR @NDK_MAJOR@)
set(OBS_ANDROID_PLUGIN_SDK_MIN_SDK @MIN_SDK@)

get_filename_component(_obs_sdk_root "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)
set(OBS_ANDROID_PLUGIN_SDK_ROOT "${_obs_sdk_root}")
set(OBS_ANDROID_PLUGIN_PACK_SCRIPT "${_obs_sdk_root}/tools/pack-obsplugin.py")
set(OBS_ANDROID_PLUGIN_ABI_CONTRACT "${_obs_sdk_root}/abi/android-plugin-abi.json")
set(OBS_ANDROID_PLUGIN_HOST_SYMBOLS "${_obs_sdk_root}/abi/obs-plugin-host-symbols.txt")

if(NOT TARGET OBS::libobs)
  add_library(OBS::libobs SHARED IMPORTED GLOBAL)
  set_target_properties(
    OBS::libobs
    PROPERTIES
      IMPORTED_LOCATION "${_obs_sdk_root}/lib/arm64-v8a/liblibobs.so"
      IMPORTED_SONAME "liblibobs.so"
      INTERFACE_INCLUDE_DIRECTORIES "${_obs_sdk_root}/include/obs;${_obs_sdk_root}/include"
  )
endif()

if(NOT TARGET OBS::frontend-api)
  add_library(OBS::frontend-api SHARED IMPORTED GLOBAL)
  set_target_properties(
    OBS::frontend-api
    PROPERTIES
      IMPORTED_LOCATION "${_obs_sdk_root}/lib/arm64-v8a/libobs-frontend-api.so"
      IMPORTED_SONAME "libobs-frontend-api.so"
      INTERFACE_INCLUDE_DIRECTORIES "${_obs_sdk_root}/include/obs"
      INTERFACE_LINK_LIBRARIES "OBS::libobs"
  )
endif()

function(obs_android_configure_plugin target)
  if(NOT ANDROID)
    message(FATAL_ERROR "OBSAndroidPlugin SDK requires Android NDK toolchain (-DCMAKE_TOOLCHAIN_FILE=...)")
  endif()
  if(NOT ANDROID_ABI STREQUAL "arm64-v8a")
    message(FATAL_ERROR "OBS for Android Plugin SDK only supports ANDROID_ABI=arm64-v8a (got '${ANDROID_ABI}')")
  endif()
  if(DEFINED ANDROID_STL AND NOT ANDROID_STL STREQUAL "" AND NOT ANDROID_STL STREQUAL "c++_shared")
    message(FATAL_ERROR "OBS for Android Plugin SDK requires ANDROID_STL=c++_shared to match host libc++_shared.so (got '${ANDROID_STL}')")
  endif()

  set_target_properties(
    ${target}
    PROPERTIES
      PREFIX ""
      SUFFIX ".so"
      POSITION_INDEPENDENT_CODE ON
      C_VISIBILITY_PRESET hidden
      CXX_VISIBILITY_PRESET hidden
      VISIBILITY_INLINES_HIDDEN ON
  )
  target_link_options(
    ${target}
    PRIVATE
      -Wl,-z,max-page-size=16384
      -Wl,--exclude-libs,ALL
  )
endfunction()

function(obs_android_configure_qt_plugin target)
  obs_android_configure_plugin(${target})
  if(NOT DEFINED Qt6_VERSION)
    find_package(Qt6 REQUIRED COMPONENTS Core Gui Widgets)
  endif()
  string(REGEX MATCH "^[0-9]+\\.[0-9]+" _obs_sdk_qt_minor "${OBS_ANDROID_PLUGIN_SDK_QT_VERSION}")
  set(_obs_found_qt_minor "${Qt6_VERSION_MAJOR}.${Qt6_VERSION_MINOR}")
  if(NOT _obs_found_qt_minor STREQUAL "${_obs_sdk_qt_minor}")
    message(
      FATAL_ERROR
        "Qt UI plugin must be built against Qt ${_obs_sdk_qt_minor}.x "
        "(SDK built with ${OBS_ANDROID_PLUGIN_SDK_QT_VERSION}, found Qt ${Qt6_VERSION}). "
        "Install a matching Android Qt ${_obs_sdk_qt_minor}.x kit."
    )
  endif()
  set_target_properties(
    ${target}
    PROPERTIES
      AUTOMOC ON
      AUTOUIC ON
      AUTORCC ON
  )
  target_link_libraries(${target} PRIVATE OBS::libobs OBS::frontend-api Qt6::Core Qt6::Gui Qt6::Widgets)
endfunction()
'''

SDK_README = """# OBS for Android Plugin SDK (v{sdk_version} · ABI v{abi_version} · arm64-v8a)

## Version Contract
- **SDK Version**: `{sdk_version}`
- **Android Plugin ABI**: `{abi_version}` (Pure-C tier `1` plugins stay compatible across Qt upgrades)
- **Qt UI Tier**: `2` (compatible within the same Qt `{qt_minor}.x` series; SDK built with `{qt_version}`, public Qt6 APIs only; `Qt_6_PRIVATE_API` forbidden)
- **Architecture**: `arm64-v8a` (16 KB ELF page alignment required: `-Wl,-z,max-page-size=16384`)
- **NDK**: `r{ndk_major}` (`ANDROID_PLATFORM=android-{min_sdk}`, `ANDROID_STL=c++_shared`)
- **SONAMEs**: `liblibobs.so` (`OBS::libobs`) and `libobs-frontend-api.so` (`OBS::frontend-api`)

## Pure-C Plugin Setup (Tier 1)
1. Include `<obs-android-plugin-abi.h>` and add `OBS_DECLARE_ANDROID_PLUGIN_ABI()` once in your module source.
2. In `CMakeLists.txt`:
   ```cmake
   find_package(OBSAndroidPlugin REQUIRED)
   add_library(my-plugin MODULE my-plugin.c)
   target_link_libraries(my-plugin PRIVATE OBS::libobs)
   obs_android_configure_plugin(my-plugin)
   ```

## Qt UI Plugin Setup (Tier 2)
1. Install official Qt `{qt_version}` (`android_arm64_v8a` + host tools for `moc`/`uic`/`rcc`).
2. Include `<QtGlobal>` and `<obs-android-plugin-abi.h>` and invoke `OBS_DECLARE_ANDROID_QT_PLUGIN_ABI()` once.
3. In `CMakeLists.txt`:
   ```cmake
   find_package(OBSAndroidPlugin REQUIRED)
   add_library(my-qt-plugin MODULE my-dock.cpp)
   obs_android_configure_qt_plugin(my-qt-plugin)
   ```
4. Register docks via `obs_frontend_add_dock_by_id()` (host owns the `OBSDock`, tabifies on phone landscape, and prevents floating).

## Package & Validate `.obsplugin`
```bash
python3 /path/to/sdk/tools/pack-obsplugin.py \\
  --binary build/my-plugin.so \\
  --data ./data \\
  --output dist/my-plugin.obsplugin
```
"""


def find_simde_dir(build_dir: Path, tools_root: Path) -> Path:
    cache_file = build_dir / "CMakeCache.txt"
    if cache_file.is_file():
        cache = cache_file.read_text(encoding="utf-8", errors="replace")
        m = re.search(r"^CMAKE_PREFIX_PATH:[^=]+=(.+)$", cache, re.MULTILINE)
        if m:
            for item in m.group(1).strip().split(";"):
                cand = Path(item.strip()) / "include/simde"
                if cand.is_dir():
                    return cand
    for cand in sorted(tools_root.glob("android-deps*/arm64-v8a/include/simde")):
        if cand.is_dir():
            return cand
    raise FileNotFoundError("Could not find simde headers in android-deps")


def copy_headers(src_root: Path, dst_root: Path):
    for hdr in src_root.rglob("*.h"):
        rel = hdr.relative_to(src_root)
        # Skip platform-specific non-Android subdirs if any
        if any(part in ("audio-monitoring", "cmake") for part in rel.parts):
            continue
        dst = dst_root / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(hdr, dst)
    for hdr in src_root.rglob("*.hpp"):
        rel = hdr.relative_to(src_root)
        if any(part in ("audio-monitoring", "cmake") for part in rel.parts):
            continue
        dst = dst_root / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(hdr, dst)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, required=True, help="OBS Android CMake build directory")
    parser.add_argument("--tools-root", type=Path, default=REPO_ROOT.parent / "build-tools")
    parser.add_argument("--output-dir", type=Path, required=True, help="Destination SDK directory")
    parser.add_argument("--tarball", type=Path, help="Optional .tar.gz output path")
    args = parser.parse_args()

    contract = json.loads(CONTRACT_PATH.read_text(encoding="utf-8"))
    libobs_so = args.build_dir / "libobs/liblibobs.so"
    fe_so = args.build_dir / "frontend/api/libobs-frontend-api.so"
    obsconfig_h = args.build_dir / "config/obsconfig.h"
    for req in (libobs_so, fe_so, obsconfig_h):
        if not req.is_file():
            parser.exit(1, f"Missing build artifact: {req}\n")

    simde_dir = find_simde_dir(args.build_dir, args.tools_root)

    out = args.output_dir
    if out.exists():
        shutil.rmtree(out)
    (out / "include/obs").mkdir(parents=True)
    (out / "lib/arm64-v8a").mkdir(parents=True)
    (out / "lib/cmake/OBSAndroidPlugin").mkdir(parents=True)
    (out / "tools").mkdir(parents=True)
    (out / "abi").mkdir(parents=True)

    copy_headers(REPO_ROOT / "obs-studio/libobs", out / "include/obs")
    shutil.copy2(obsconfig_h, out / "include/obs/obsconfig.h")
    shutil.copy2(REPO_ROOT / "obs-studio/frontend/api/obs-frontend-api.h", out / "include/obs/obs-frontend-api.h")
    shutil.copytree(simde_dir, out / "include/simde")

    shutil.copy2(libobs_so, out / "lib/arm64-v8a/liblibobs.so")
    shutil.copy2(fe_so, out / "lib/arm64-v8a/libobs-frontend-api.so")

    qt_ver = str(contract.get("qt_version", "6.12.1"))
    qt_minor = ".".join(qt_ver.split(".")[:2])
    cmake_text = (
        OBS_SDK_CMAKE
        .replace("@SDK_VERSION@", str(contract.get("sdk_version", "2.0.0")))
        .replace("@ABI_VERSION@", str(contract["abi_version"]))
        .replace("@QT_VERSION@", qt_ver)
        .replace("@NDK_MAJOR@", str(contract["ndk_major"]))
        .replace("@MIN_SDK@", str(contract["min_sdk"]))
    )
    (out / "lib/cmake/OBSAndroidPlugin/OBSAndroidPluginConfig.cmake").write_text(cmake_text, encoding="utf-8")
    shutil.copy2(PACK_SCRIPT, out / "tools/pack-obsplugin.py")
    shutil.copy2(CONTRACT_PATH, out / "abi/android-plugin-abi.json")
    host_syms = args.build_dir / "frontend/android-build/assets/obs-plugin-host-symbols.txt"
    if host_syms.is_file():
        shutil.copy2(host_syms, out / "abi/obs-plugin-host-symbols.txt")
    (out / "README.md").write_text(
        SDK_README.format(
            sdk_version=contract.get("sdk_version", "2.0.0"),
            abi_version=contract["abi_version"],
            qt_version=qt_ver,
            qt_minor=qt_minor,
            ndk_major=contract["ndk_major"],
            min_sdk=contract["min_sdk"],
        ),
        encoding="utf-8",
    )

    if args.tarball:
        args.tarball.parent.mkdir(parents=True, exist_ok=True)
        with tarfile.open(args.tarball, "w:gz") as tf:
            tf.add(out, arcname=out.name)
        print(f"PASS: exported SDK tarball {args.tarball}")
    print(
        f"PASS: exported OBS for Android Plugin SDK v{contract.get('sdk_version', '2.0.0')} "
        f"(ABI v{contract['abi_version']}, Qt {qt_ver}) -> {out}"
    )


if __name__ == "__main__":
    main()
