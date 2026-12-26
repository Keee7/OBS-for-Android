#!/usr/bin/env python3
"""Verify OBS for Android third-party native plugin ABI layout & exported symbols.

Cross-compiles a compile-time layout probe with the Android NDK (aarch64-linux-android29)
to extract exact sizeof/offsetof values of public ABI structs, verifies synchronization
between obs-android-plugin-abi.h, OBSAndroidPluginAllowlist.hpp, and
scripts/android-plugin-abi.json, and optionally verifies exported dynamic symbols of
liblibobs.so and libobs-frontend-api.so in a build dir or APK.
"""
import argparse
import json
import os
import re
import struct
import subprocess
import sys
import tempfile
from pathlib import Path
from zipfile import ZipFile

REPO_ROOT = Path(__file__).resolve().parents[1]
BASELINE_PATH = Path(__file__).with_name("android-plugin-abi.json")
ABI_HEADER = REPO_ROOT / "obs-studio/libobs/obs-android-plugin-abi.h"
ALLOWLIST_HEADER = REPO_ROOT / "obs-studio/frontend/utility/OBSAndroidPluginAllowlist.hpp"

# Public structs whose binary layout is part of the v1 pure-C plugin ABI contract.
# Format: (struct_type, [field_names...])
PROBE_STRUCTS = [
    ("struct obs_source_frame", [
        "data", "linesize", "width", "height", "timestamp", "format",
        "color_matrix", "full_range", "max_luminance", "flip", "flags", "trc",
        "refs", "prev_frame", "android_ahb", "android_ahb_fence_fd",
    ]),
    ("struct obs_source_frame2", [
        "data", "linesize", "width", "height", "timestamp", "format",
        "range", "color_matrix", "flip", "flags", "trc",
    ]),
    ("struct obs_source_audio", [
        "data", "frames", "speakers", "format", "samples_per_sec", "timestamp",
    ]),
    ("struct obs_audio_data", [
        "data", "frames", "timestamp",
    ]),
    ("struct obs_source_info", [
        "id", "type", "output_flags", "get_name", "create", "destroy",
        "get_width", "get_height", "get_defaults", "get_properties", "update",
        "video_tick", "video_render", "filter_video", "filter_audio",
        "icon_type", "version",
    ]),
    ("struct obs_encoder_info", [
        "id", "type", "codec", "get_name", "create", "destroy",
        "encode", "get_frame_size", "get_defaults", "get_properties",
        "update", "get_extra_data", "get_sei_data", "get_audio_info",
        "get_video_info", "caps", "encode_texture", "encode_texture2",
    ]),
    ("struct encoder_texture", [
        "handle", "tex", "android_backlogged_repeat", "android_dropped_overload",
    ]),
    ("struct encoder_packet", [
        "data", "size", "pts", "dts", "timebase_num", "timebase_den",
        "type", "keyframe", "dts_usec", "sys_dts_usec", "priority",
        "drop_priority", "track_idx", "encoder",
    ]),
    ("struct obs_output_info", [
        "id", "flags", "get_name", "create", "destroy", "start", "stop",
        "raw_video", "raw_audio", "encoded_packet", "update", "get_defaults",
        "get_properties", "encoded_video_codecs", "encoded_audio_codecs",
        "protocols",
    ]),
    ("struct obs_service_info", [
        "id", "get_name", "create", "destroy", "get_defaults", "get_properties",
        "update", "get_url", "get_key", "get_protocol",
    ]),
    ("struct obs_video_info", [
        "graphics_module", "fps_num", "fps_den", "base_width", "base_height",
        "output_width", "output_height", "output_format", "adapter",
        "gpu_conversion", "colorspace", "range", "scale_type",
    ]),
    ("struct obs_audio_info", [
        "samples_per_sec", "speakers",
    ]),
    ("struct obs_frontend_source_list", ["sources"]),
    ("struct obs_frontend_canvas_list", ["canvases"]),
    ("struct obs_android_plugin_abi_note_desc", [
        "magic", "struct_version", "abi_version", "tier",
        "ndk_major", "min_sdk", "libobs_api_ver", "qt_version",
    ]),
    ("struct obs_android_plugin_abi_elf_note", [
        "namesz", "descsz", "type", "name", "desc",
    ]),
]


def load_toolchain_versions():
    env_file = Path(__file__).with_name("toolchain-versions.env")
    versions = {}
    if env_file.is_file():
        for raw in env_file.read_text(encoding="utf-8").splitlines():
            line = raw.strip()
            if line and not line.startswith("#") and "=" in line:
                k, v = line.split("=", 1)
                versions[k.strip()] = v.strip()
    return versions


def find_ndk_dir(tools_root: Path, explicit: Path | None) -> Path:
    if explicit and explicit.is_dir():
        return explicit
    tc = load_toolchain_versions()
    ndk_ver = tc.get("NDK_VERSION", "r30")
    m = re.match(r"^[rR]?(\d+)", ndk_ver)
    major = m.group(1) if m else ""
    candidates = []
    for env_var in ("ANDROID_NDK_HOME", "ANDROID_NDK_ROOT", "NDK_ROOT"):
        val = os.environ.get(env_var)
        if val:
            candidates.append(Path(val))
    candidates.extend([
        tools_root / f"android-ndk-{ndk_ver}",
        tools_root / "ndk" / f"android-ndk-{ndk_ver}",
        tools_root / "android-ndk",
    ])
    for ndk_parent in (tools_root / "ndk", tools_root / "android-sdk/ndk"):
        if ndk_parent.is_dir():
            candidates.extend(sorted(ndk_parent.iterdir(), reverse=True))
    for cand in candidates:
        props = cand / "source.properties"
        if props.is_file():
            text = props.read_text(encoding="utf-8", errors="replace")
            if not major or re.search(rf"^Pkg\.Revision\s*=\s*{major}\.", text, re.MULTILINE):
                return cand
    raise FileNotFoundError(f"Android NDK ({ndk_ver}) not found under {tools_root}")


def ndk_host_tag(ndk_dir: Path) -> str:
    prebuilt = ndk_dir / "toolchains/llvm/prebuilt"
    for tag in ("windows-x86_64", "linux-x86_64", "darwin-x86_64", "darwin-arm64"):
        if (prebuilt / tag).is_dir():
            return tag
    raise FileNotFoundError(f"No LLVM prebuilt host directory under {prebuilt}")


def parse_header_defines():
    text = ABI_HEADER.read_text(encoding="utf-8")
    defs = {}
    for name in (
        "OBS_ANDROID_PLUGIN_ABI_VERSION",
        "OBS_ANDROID_PLUGIN_NDK_MAJOR",
        "OBS_ANDROID_PLUGIN_MIN_SDK",
    ):
        m = re.search(rf"^#define\s+{name}\s+(\d+)u?\b", text, re.MULTILINE)
        if not m:
            raise ValueError(f"Missing #define {name} in {ABI_HEADER}")
        defs[name] = int(m.group(1))
    m_sdk = re.search(r'^#define\s+OBS_ANDROID_PLUGIN_SDK_VERSION\s+"([^"]+)"', text, re.MULTILINE)
    if not m_sdk:
        raise ValueError(f"Missing #define OBS_ANDROID_PLUGIN_SDK_VERSION in {ABI_HEADER}")
    defs["OBS_ANDROID_PLUGIN_SDK_VERSION"] = m_sdk.group(1)
    return defs


def parse_allowlist_header():
    text = ALLOWLIST_HEADER.read_text(encoding="utf-8")

    def extract_array(var_name: str):
        m = re.search(rf"{var_name}\s*=\s*\{{([^}}]+)\}};", text, re.DOTALL)
        if not m:
            raise ValueError(f"Missing {var_name} in {ALLOWLIST_HEADER}")
        return re.findall(r'"([^"]+)"', m.group(1))

    return {
        "allowed_dt_needed": extract_array("kAllowedDtNeeded"),
        "allowed_qt_ui_dt_needed": extract_array("kAllowedQtUiDtNeeded"),
        "forbidden_qt_private_symbols": extract_array("kForbiddenQtPrivateSymbols"),
        "allowed_frontend_api_symbols": extract_array("kAllowedFrontendApiSymbols"),
        "allowed_qt_ui_frontend_api_symbols": extract_array("kAllowedQtUiFrontendApiSymbols"),
    }


def find_deps_include_dirs(tools_root: Path, build_dir: Path | None, explicit: Path | None) -> list[Path]:
    dirs = []
    if explicit and explicit.is_dir():
        dirs.append(explicit)
    if build_dir and (build_dir / "CMakeCache.txt").is_file():
        cache = (build_dir / "CMakeCache.txt").read_text(encoding="utf-8", errors="replace")
        for m in re.finditer(r"^(?:SIMDe_INCLUDE_DIR|ANDROID_USB_INCLUDE_DIR):[^=]+=(.+)$", cache, re.MULTILINE):
            p = Path(m.group(1).strip())
            if p.is_dir() and p not in dirs:
                dirs.append(p)
        m = re.search(r"^CMAKE_PREFIX_PATH:[^=]+=(.+)$", cache, re.MULTILINE)
        if m:
            for item in m.group(1).strip().split(";"):
                inc = Path(item.strip()) / "include"
                if (inc / "simde").is_dir() and inc not in dirs:
                    dirs.append(inc)
    for cand in sorted(tools_root.glob("android-deps*/arm64-v8a/include")):
        if (cand / "simde").is_dir() and cand not in dirs:
            dirs.append(cand)
    return dirs


def probe_struct_layouts(ndk_dir: Path, build_dir: Path | None, deps_includes: list[Path]) -> tuple[dict, Path]:
    host = ndk_host_tag(ndk_dir)
    bin_dir = ndk_dir / "toolchains/llvm/prebuilt" / host / "bin"
    ext = ".cmd" if os.name == "nt" else ""
    clang = bin_dir / ("aarch64-linux-android29-clang" + ext)
    readelf = bin_dir / ("llvm-readelf" + (".exe" if os.name == "nt" else ""))
    if not clang.is_file():
        clang = bin_dir / ("clang" + (".exe" if os.name == "nt" else ""))

    lines = [
        "#include <stddef.h>",
        "#include <stdint.h>",
        "#include <obs.h>",
        "#include <obs-android-plugin-abi.h>",
        "#include <obs-frontend-api.h>",
        "",
        "struct abi_entry { uint32_t kind; uint32_t value; char label[120]; };",
        '__attribute__((used, section(".obs_abi_probe"))) static const struct abi_entry kProbe[] = {',
    ]
    for stype, fields in PROBE_STRUCTS:
        lines.append(f'    {{1u, (uint32_t)sizeof({stype}), "{stype}"}},')
        for field in fields:
            lines.append(f'    {{2u, (uint32_t)offsetof({stype}, {field}), "{stype}.{field}"}},')
    lines.append("};")

    config_dir = (build_dir / "config") if build_dir else Path()
    with tempfile.TemporaryDirectory(prefix="obs-abi-probe-") as tmp:
        src = Path(tmp) / "probe.c"
        obj = Path(tmp) / "probe.o"
        src.write_text("\n".join(lines) + "\n", encoding="utf-8")
        cmd = [
            str(clang),
            "--target=aarch64-linux-android29",
            "-c",
            "-std=c11",
            "-D__ANDROID__",
            f"-I{REPO_ROOT / 'obs-studio/libobs'}",
            f"-I{REPO_ROOT / 'obs-studio/frontend/api'}",
        ]
        for inc in deps_includes:
            cmd.append(f"-I{inc}")
        if config_dir.is_dir():
            cmd.append(f"-I{config_dir}")
        else:
            # Generate minimal obsconfig.h for header-only CI runs without a build dir.
            gen = Path(tmp) / "gen"
            gen.mkdir()
            (gen / "obsconfig.h").write_text(
                '#pragma once\n#define OBS_DATA_PATH "share/obs"\n'
                '#define OBS_INSTALL_PREFIX ""\n#define OBS_PLUGIN_DESTINATION "lib/obs-plugins"\n'
                '#define OBS_RELATIVE_PREFIX ""\n#define OBS_RELEASE_CANDIDATE 0\n'
                '#define OBS_BETA 0\n',
                encoding="utf-8",
            )
            cmd.append(f"-I{gen}")
        if not any((inc / "simde").is_dir() for inc in deps_includes):
            # Fallback stub only for header-only CI runs without android-deps:
            # simde types are 16-byte aligned vectors (128-bit __m128).
            simde_dir = Path(tmp) / "simde-stub/simde/x86"
            simde_dir.mkdir(parents=True)
            (simde_dir / "sse2.h").write_text(
                "typedef float simde__m128 __attribute__((__vector_size__(16), __aligned__(16)));\n"
                "typedef long long simde__m128i __attribute__((__vector_size__(16), __aligned__(16)));\n"
                "typedef double simde__m128d __attribute__((__vector_size__(16), __aligned__(16)));\n"
                "#define __m128 simde__m128\n"
                "#define __m128i simde__m128i\n"
                "#define __m128d simde__m128d\n",
                encoding="utf-8",
            )
            cmd.append(f"-I{Path(tmp) / 'simde-stub'}")
        cmd.extend(["-o", str(obj), str(src)])
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode != 0:
            raise RuntimeError(f"ABI probe compile failed:\n{res.stderr}\n{res.stdout}")

        # Parse .obs_abi_probe section directly from the ELF64 object file.
        data = obj.read_bytes()
        e_shoff = struct.unpack_from("<Q", data, 40)[0]
        e_shentsize = struct.unpack_from("<H", data, 58)[0]
        e_shnum = struct.unpack_from("<H", data, 60)[0]
        e_shstrndx = struct.unpack_from("<H", data, 62)[0]
        shstr_off = struct.unpack_from("<Q", data, e_shoff + e_shstrndx * e_shentsize + 24)[0]
        shstr_sz = struct.unpack_from("<Q", data, e_shoff + e_shstrndx * e_shentsize + 32)[0]
        shstr = data[shstr_off:shstr_off + shstr_sz]

        sec_bytes = None
        for i in range(e_shnum):
            base = e_shoff + i * e_shentsize
            sh_name = struct.unpack_from("<I", data, base)[0]
            end = shstr.index(0, sh_name)
            name = shstr[sh_name:end].decode("ascii", errors="replace")
            if name == ".obs_abi_probe":
                off = struct.unpack_from("<Q", data, base + 24)[0]
                sz = struct.unpack_from("<Q", data, base + 32)[0]
                sec_bytes = data[off:off + sz]
                break
        if sec_bytes is None:
            raise RuntimeError("Missing .obs_abi_probe section in compiled probe object")

        layouts = {}
        entry_sz = 128
        for pos in range(0, len(sec_bytes), entry_sz):
            kind, value = struct.unpack_from("<II", sec_bytes, pos)
            raw_label = sec_bytes[pos + 8:pos + entry_sz]
            label = raw_label.split(b"\x00", 1)[0].decode("ascii")
            if kind == 1:
                layouts[label] = {"size": value, "offsets": {}}
            elif kind == 2:
                stype, field = label.rsplit(".", 1)
                layouts[stype]["offsets"][field] = value
        return layouts, readelf


def read_exported_symbols(readelf: Path, so_path: Path) -> set[str]:
    out = subprocess.check_output(
        [str(readelf), "--dyn-syms", "--wide", str(so_path)],
        encoding="utf-8",
        errors="replace",
    )
    defined = set()
    for line in out.splitlines():
        fields = line.split()
        if len(fields) < 8 or not fields[0].endswith(":"):
            continue
        if fields[6] != "UND" and fields[4] in ("GLOBAL", "WEAK") and fields[5] == "DEFAULT":
            defined.add(fields[7].split("@", 1)[0])
    return defined


def collect_current_state(ndk_dir: Path, build_dir: Path | None, deps_includes: list[Path]):
    defs = parse_header_defines()
    allow = parse_allowlist_header()
    tc = load_toolchain_versions()
    layouts, readelf = probe_struct_layouts(ndk_dir, build_dir, deps_includes)
    return {
        "sdk_version": defs["OBS_ANDROID_PLUGIN_SDK_VERSION"],
        "abi_version": defs["OBS_ANDROID_PLUGIN_ABI_VERSION"],
        "qt_version": tc.get("QT_VERSION", "6.12.0"),
        "ndk_major": defs["OBS_ANDROID_PLUGIN_NDK_MAJOR"],
        "min_sdk": defs["OBS_ANDROID_PLUGIN_MIN_SDK"],
        "arch": "arm64-v8a",
        "sonames": {
            "libobs": "liblibobs.so",
            "frontend_api": "libobs-frontend-api.so",
        },
        "allowed_dt_needed": allow["allowed_dt_needed"],
        "allowed_qt_ui_dt_needed": allow["allowed_qt_ui_dt_needed"],
        "forbidden_qt_private_symbols": allow["forbidden_qt_private_symbols"],
        "allowed_frontend_api_symbols": allow["allowed_frontend_api_symbols"],
        "allowed_qt_ui_frontend_api_symbols": allow["allowed_qt_ui_frontend_api_symbols"],
        "required_libobs_exports": [
            "obs_android_host_plugin_abi_version",
            "obs_android_get_java_vm",
            "obs_android_get_app_context",
            "obs_android_storage_open",
            "obs_register_source_s",
            "obs_register_encoder_s",
            "obs_register_output_s",
            "obs_register_service_s",
            "obs_find_module_file",
            "obs_properties_create",
        ],
        "struct_layouts": layouts,
    }, readelf


def verify_exports(readelf: Path, state: dict, apk: Path | None, build_dir: Path | None, errors: list[str]):
    with tempfile.TemporaryDirectory(prefix="obs-abi-syms-") as tmp:
        libobs_so = None
        fe_so = None
        if apk and apk.is_file():
            with ZipFile(apk) as zf:
                names = set(zf.namelist())
                for target, member in (("liblibobs.so", "lib/arm64-v8a/liblibobs.so"),
                                       ("libobs-frontend-api.so", "lib/arm64-v8a/libobs-frontend-api.so")):
                    if member not in names:
                        errors.append(f"APK missing {member}")
                    else:
                        out = Path(tmp) / target
                        out.write_bytes(zf.read(member))
                        if target == "liblibobs.so":
                            libobs_so = out
                        else:
                            fe_so = out
                for qt_lib in state["allowed_qt_ui_dt_needed"]:
                    member = f"lib/arm64-v8a/{qt_lib}"
                    if member not in names:
                        errors.append(f"APK missing allowlisted Qt library {member}")
                if "assets/obs-plugin-host-symbols.txt" not in names:
                    errors.append("APK missing static host symbol manifest assets/obs-plugin-host-symbols.txt")
        elif build_dir and build_dir.is_dir():
            c_libobs = build_dir / "libobs/liblibobs.so"
            c_fe = build_dir / "frontend/api/libobs-frontend-api.so"
            if c_libobs.is_file():
                libobs_so = c_libobs
            if c_fe.is_file():
                fe_so = c_fe

        if libobs_so:
            syms = read_exported_symbols(readelf, libobs_so)
            missing = sorted(set(state["required_libobs_exports"]) - syms)
            if missing:
                errors.append("liblibobs.so missing required ABI exports: " + ", ".join(missing))
        if fe_so:
            syms = read_exported_symbols(readelf, fe_so)
            all_fe = set(state["allowed_frontend_api_symbols"]) | set(state["allowed_qt_ui_frontend_api_symbols"])
            missing = sorted(all_fe - syms)
            if missing:
                errors.append("libobs-frontend-api.so missing allowlisted symbols: " + ", ".join(missing))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tools-root", type=Path, default=REPO_ROOT.parent / "build-tools")
    parser.add_argument("--ndk-dir", type=Path)
    parser.add_argument("--build-dir", type=Path, default=REPO_ROOT.parent / "build-tools/build-obs33-arm64-qt6120-review")
    parser.add_argument("--deps-include-dir", type=Path, help="Optional android-deps include dir containing simde/")
    parser.add_argument("--apk", type=Path, help="Optional APK to verify exported dynamic symbols")
    parser.add_argument("--write-baseline", action="store_true", help="Write current ABI snapshot to scripts/android-plugin-abi.json")
    args = parser.parse_args()

    ndk_dir = find_ndk_dir(args.tools_root, args.ndk_dir)
    build_dir = args.build_dir if (args.build_dir and str(args.build_dir).strip() and args.build_dir.is_dir()) else None
    deps_includes = find_deps_include_dirs(args.tools_root, build_dir, args.deps_include_dir)
    current, readelf = collect_current_state(ndk_dir, build_dir, deps_includes)

    if args.write_baseline:
        BASELINE_PATH.write_text(json.dumps(current, indent=2, sort_keys=False) + "\n", encoding="utf-8")
        print(f"Wrote ABI baseline v{current['abi_version']} to {BASELINE_PATH}")
        return 0

    if not BASELINE_PATH.is_file():
        print(f"FAIL: missing baseline {BASELINE_PATH}", file=sys.stderr)
        return 1

    baseline = json.loads(BASELINE_PATH.read_text(encoding="utf-8"))
    errors = []

    for key in ("sdk_version", "abi_version", "qt_version", "ndk_major", "min_sdk", "arch", "sonames",
                "allowed_dt_needed", "allowed_qt_ui_dt_needed", "forbidden_qt_private_symbols",
                "allowed_frontend_api_symbols", "allowed_qt_ui_frontend_api_symbols", "required_libobs_exports"):
        if current[key] != baseline.get(key):
            errors.append(f"ABI metadata mismatch for '{key}': baseline={baseline.get(key)!r} vs current={current[key]!r}")

    base_layouts = baseline.get("struct_layouts", {})
    for stype, cur_info in current["struct_layouts"].items():
        if stype not in base_layouts:
            errors.append(f"Struct '{stype}' missing from baseline; bump ABI or update baseline")
            continue
        b_info = base_layouts[stype]
        if cur_info["size"] != b_info.get("size"):
            errors.append(
                f"ABI BREAK: sizeof({stype}) changed from {b_info.get('size')} to {cur_info['size']} "
                f"(increment OBS_ANDROID_PLUGIN_ABI_VERSION and regenerate baseline)"
            )
        for field, off in cur_info["offsets"].items():
            boff = b_info.get("offsets", {}).get(field)
            if off != boff:
                errors.append(
                    f"ABI BREAK: offsetof({stype}, {field}) changed from {boff} to {off} "
                    f"(increment OBS_ANDROID_PLUGIN_ABI_VERSION and regenerate baseline)"
                )

    verify_exports(readelf, current, args.apk, args.build_dir, errors)

    if errors:
        for e in errors:
            print("FAIL:", e, file=sys.stderr)
        return 1

    print(
        f"PASS: Android plugin SDK v{current['sdk_version']} / ABI v{current['abi_version']} "
        f"(Qt {current['qt_version']}) verified "
        f"({len(current['struct_layouts'])} structs, "
        f"{len(current['allowed_frontend_api_symbols'])} pure-c + "
        f"{len(current['allowed_qt_ui_frontend_api_symbols'])} qt-ui frontend symbols)"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
