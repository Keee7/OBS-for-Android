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

OBS_SDK_CMAKE = r'''# OBS for Android Plugin SDK (v1 · Pure-C · arm64-v8a)
include_guard(GLOBAL)

set(OBS_ANDROID_PLUGIN_SDK_ABI_VERSION @ABI_VERSION@)
set(OBS_ANDROID_PLUGIN_SDK_NDK_MAJOR @NDK_MAJOR@)
set(OBS_ANDROID_PLUGIN_SDK_MIN_SDK @MIN_SDK@)

get_filename_component(_obs_sdk_root "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)
set(OBS_ANDROID_PLUGIN_SDK_ROOT "${_obs_sdk_root}")
set(OBS_ANDROID_PLUGIN_PACK_SCRIPT "${_obs_sdk_root}/tools/pack-obsplugin.py")
set(OBS_ANDROID_PLUGIN_ABI_CONTRACT "${_obs_sdk_root}/abi/android-plugin-abi.json")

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
    message(FATAL_ERROR "OBS for Android Plugin SDK v1 only supports ANDROID_ABI=arm64-v8a (got '${ANDROID_ABI}')")
  endif()
  if(DEFINED ANDROID_STL AND NOT ANDROID_STL STREQUAL "" AND NOT ANDROID_STL STREQUAL "c++_shared")
    message(FATAL_ERROR "OBS for Android Plugin SDK v1 requires ANDROID_STL=c++_shared to match host libc++_shared.so (got '${ANDROID_STL}')")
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
'''

SDK_README = """# OBS for Android Plugin SDK (v1 · Pure-C · arm64-v8a)

## ABI Contract
- **ABI Version**: `OBS_ANDROID_PLUGIN_ABI_VERSION = {abi_version}` (strict exact match in v1)
- **Architecture**: `arm64-v8a` (16 KB ELF page alignment required: `-Wl,-z,max-page-size=16384`)
- **NDK**: `r{ndk_major}` (`ANDROID_PLATFORM=android-{min_sdk}`, `ANDROID_STL=c++_shared` for C++)
- **SONAMEs**: `liblibobs.so` (`OBS::libobs`) and `libobs-frontend-api.so` (`OBS::frontend-api`)
- **Disallowed in v1**: Qt6 libraries, Qt/UI `obs-frontend-api` calls, arbitrary private `.so` dependencies (static-link third-party libs with `-fvisibility=hidden` and `-Wl,--exclude-libs,ALL`).

## Minimal Plugin Setup
1. Include `<obs-android-plugin-abi.h>` and add `OBS_DECLARE_ANDROID_PLUGIN_ABI()` once in your module `.c`/`.cpp`.
2. In `CMakeLists.txt`:
   ```cmake
   find_package(OBSAndroidPlugin REQUIRED)
   add_library(my-plugin MODULE my-plugin.c)
   target_link_libraries(my-plugin PRIVATE OBS::libobs) # + OBS::frontend-api if needed
   obs_android_configure_plugin(my-plugin)
   ```
3. Configure & build with Android NDK `r{ndk_major}`:
   ```bash
   cmake -S . -B build -G Ninja \\
     -DCMAKE_TOOLCHAIN_FILE=$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake \\
     -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-{min_sdk} -DANDROID_STL=c++_shared \\
     -DOBSAndroidPlugin_DIR=/path/to/sdk/lib/cmake/OBSAndroidPlugin
   cmake --build build
   ```
4. Package & validate `.obsplugin`:
   ```bash
   python3 /path/to/sdk/tools/pack-obsplugin.py \\
     --binary build/my-plugin.so \\
     --data ./data \\
     --output dist/my-plugin.obsplugin
   ```

## Pure-C `obs-frontend-api` Thread Contract
- `obs_frontend_event_cb`, `obs_frontend_save_cb`, and `obs_frontend_preload_cb` fire on the Qt UI thread; never block inside them.
- Never synchronously rebuild OBS properties from a source update callback.
- Only symbols listed in `abi/android-plugin-abi.json` (`allowed_frontend_api_symbols`) are accepted by the v1 installer.

## OpenGL ES 3.x `.effect` Shader Notes
- Android uses `libobs-opengl` over OpenGL ES 3.x.
- Avoid desktop-only D3D11/GLSL extensions, implicit int/float conversions, and unsupported sampler states; test shaders on-device.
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

    cmake_text = (
        OBS_SDK_CMAKE
        .replace("@ABI_VERSION@", str(contract["abi_version"]))
        .replace("@NDK_MAJOR@", str(contract["ndk_major"]))
        .replace("@MIN_SDK@", str(contract["min_sdk"]))
    )
    (out / "lib/cmake/OBSAndroidPlugin/OBSAndroidPluginConfig.cmake").write_text(cmake_text, encoding="utf-8")
    shutil.copy2(PACK_SCRIPT, out / "tools/pack-obsplugin.py")
    shutil.copy2(CONTRACT_PATH, out / "abi/android-plugin-abi.json")
    (out / "README.md").write_text(
        SDK_README.format(
            abi_version=contract["abi_version"],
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
    print(f"PASS: exported OBS for Android Plugin SDK v{contract['abi_version']} -> {out}")


if __name__ == "__main__":
    main()
