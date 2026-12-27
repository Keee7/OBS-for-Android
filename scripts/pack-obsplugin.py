#!/usr/bin/env python3
"""Validate and package an Android arm64-v8a OBS plugin (pure-c or qt-ui) into a .obsplugin archive."""
import argparse
import hashlib
import json
import re
import struct
import sys
from pathlib import Path
from zipfile import ZIP_DEFLATED, ZipFile, ZipInfo

MODULE_RE = re.compile(r"^[a-zA-Z0-9][a-zA-Z0-9_-]{0,63}$")
PT_LOAD = 1
SHT_STRTAB = 3
SHT_DYNAMIC = 6
SHT_DYNSYM = 11
SHT_GNU_VERNEED = 0x6FFFFFFE
SHT_GNU_VERSYM = 0x6FFFFFFF
DT_NULL = 0
DT_NEEDED = 1
SHN_UNDEF = 0
STB_GLOBAL = 1
STB_WEAK = 2

ABI_NOTE_SECTION = ".note.obs.android.abi"
ABI_NOTE_NAME = b"OBS_ANDROID_ABI\x00"
ABI_NOTE_TYPE = 0x4F425331
ABI_NOTE_MAGIC = 0x41424F53
ABI_NOTE_STRUCT_VER = 1
TIER_PURE_C = 1
TIER_QT_UI = 2

def default_contract_path() -> Path:
    sibling = Path(__file__).resolve().with_name("android-plugin-abi.json")
    if sibling.is_file():
        return sibling
    sdk_abi = Path(__file__).resolve().parent.parent / "abi/android-plugin-abi.json"
    if sdk_abi.is_file():
        return sdk_abi
    return sibling


DEFAULT_CONTRACT = default_contract_path()


def read_cstr(buf: bytes, table_off: int, table_sz: int, idx: int) -> str:
    if idx >= table_sz:
        return ""
    start = table_off + idx
    end = buf.find(b"\x00", start, table_off + table_sz)
    if end < 0:
        end = table_off + table_sz
    return buf[start:end].decode("utf-8", errors="replace")


def format_qt_version(encoded: int) -> str:
    if encoded == 0:
        return ""
    return f"{(encoded >> 16) & 0xFF}.{(encoded >> 8) & 0xFF}.{encoded & 0xFF}"


def qt_minor_series(version_str: str) -> tuple[int, int] | None:
    parts = version_str.split(".")
    if len(parts) != 3 or not all(p.isdigit() for p in parts):
        return None
    return int(parts[0]), int(parts[1])


def parse_host_symbol_manifest(path: Path) -> dict[str, set[str]]:
    libs: dict[str, set[str]] = {}
    current: set[str] | None = None
    for raw in path.read_text(encoding="utf-8").splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        if line.startswith("@"):
            current = libs.setdefault(line[1:], set())
        elif current is not None:
            current.add(line)
    return libs


def parse_verneed_map(data: bytes, sections: list[dict], verneed_sec: dict | None) -> dict[int, tuple[str, str]]:
    ver_map: dict[int, tuple[str, str]] = {}
    if not verneed_sec or verneed_sec["size"] == 0:
        return ver_map
    str_sec = sections[verneed_sec["link"]]
    pos = 0
    max_entries = verneed_sec["info"] or 256
    for _ in range(max_entries):
        if pos + 16 > verneed_sec["size"]:
            break
        base = verneed_sec["offset"] + pos
        _vn_ver, vn_cnt, vn_file, vn_aux, vn_next = struct.unpack_from("<HHIII", data, base)
        lib_name = read_cstr(data, str_sec["offset"], str_sec["size"], vn_file)
        aux_pos = pos + vn_aux
        for _ in range(vn_cnt):
            if aux_pos + 16 > verneed_sec["size"]:
                break
            a_base = verneed_sec["offset"] + aux_pos
            _vna_hash, _vna_flags, vna_other, vna_name, vna_next = struct.unpack_from("<IHHII", data, a_base)
            ver_idx = vna_other & 0x7FFF
            ver_name = read_cstr(data, str_sec["offset"], str_sec["size"], vna_name)
            if ver_idx >= 2 and ver_name:
                ver_map[ver_idx] = (lib_name, ver_name)
            if vna_next == 0:
                break
            aux_pos += vna_next
        if vn_next == 0:
            break
        pos += vn_next
    return ver_map


def inspect_elf(so_path: Path, contract: dict, host_symbols: dict[str, set[str]] | None = None) -> dict:
    data = so_path.read_bytes()
    if len(data) < 64 or data[:4] != b"\x7fELF":
        raise ValueError(f"Not an ELF file: {so_path}")
    if data[4] != 2 or data[5] != 1:
        raise ValueError(f"Expected 64-bit little-endian ELF: {so_path}")
    e_type, e_machine = struct.unpack_from("<HH", data, 16)
    if e_type != 3:
        raise ValueError(f"Expected ET_DYN shared object (got e_type={e_type}): {so_path}")
    if e_machine != 183:
        raise ValueError(f"Expected EM_AARCH64 (183), got {e_machine}: {so_path}")

    e_phoff, e_shoff = struct.unpack_from("<QQ", data, 32)
    e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHHHH", data, 54)

    min_align = None
    for i in range(e_phnum):
        base = e_phoff + i * e_phentsize
        p_type = struct.unpack_from("<I", data, base)[0]
        if p_type == PT_LOAD:
            p_align = struct.unpack_from("<Q", data, base + 48)[0]
            min_align = p_align if min_align is None else min(min_align, p_align)
    if min_align is None or min_align < 16384:
        raise ValueError(
            f"Binary is not 16 KB page-aligned (min PT_LOAD p_align={min_align}); "
            "link with -Wl,-z,max-page-size=16384"
        )

    sections = []
    for i in range(e_shnum):
        base = e_shoff + i * e_shentsize
        sh_name, sh_type = struct.unpack_from("<II", data, base)
        sh_offset, sh_size = struct.unpack_from("<QQ", data, base + 24)
        sh_link, sh_info = struct.unpack_from("<II", data, base + 40)
        sh_entsize = struct.unpack_from("<Q", data, base + 56)[0]
        sections.append({
            "name_idx": sh_name,
            "type": sh_type,
            "offset": sh_offset,
            "size": sh_size,
            "link": sh_link,
            "info": sh_info,
            "entsize": sh_entsize,
        })
    shstr = sections[e_shstrndx]
    for sec in sections:
        sec["name"] = read_cstr(data, shstr["offset"], shstr["size"], sec["name_idx"])

    abi_sec = next((s for s in sections if s["name"] == ABI_NOTE_SECTION), None)
    if not abi_sec or abi_sec["size"] < 60:
        raise ValueError(
            f"Missing {ABI_NOTE_SECTION} section in {so_path.name}; "
            "add OBS_DECLARE_ANDROID_PLUGIN_ABI() from <obs-android-plugin-abi.h>"
        )
    nb = abi_sec["offset"]
    namesz, descsz, ntype = struct.unpack_from("<III", data, nb)
    nname = data[nb + 12:nb + 28]
    if namesz != 16 or descsz != 32 or ntype != ABI_NOTE_TYPE or nname != ABI_NOTE_NAME:
        raise ValueError(f"Malformed {ABI_NOTE_SECTION} header in {so_path.name}")
    magic, struct_ver, abi_ver, tier, ndk_major, min_sdk, libobs_api_ver, qt_ver_enc = struct.unpack_from(
        "<8I", data, nb + 28
    )
    if magic != ABI_NOTE_MAGIC or struct_ver != ABI_NOTE_STRUCT_VER:
        raise ValueError(f"Invalid ABI note magic/version in {so_path.name}")
    if tier not in (TIER_PURE_C, TIER_QT_UI):
        raise ValueError(f"Unsupported plugin tier={tier}")
    is_qt_ui = (tier == TIER_QT_UI)
    qt_version_str = format_qt_version(qt_ver_enc) if is_qt_ui else ""
    if is_qt_ui:
        expected_qt = contract.get("qt_version", "")
        elf_series = qt_minor_series(qt_version_str)
        exp_series = qt_minor_series(expected_qt)
        if not elf_series or not exp_series or elf_series != exp_series:
            raise ValueError(
                f"Qt major.minor mismatch: ELF={qt_version_str or '0'}, contract={expected_qt} (requires {expected_qt.rsplit('.', 1)[0]}.x)"
            )
    elif qt_ver_enc != 0:
        raise ValueError(f"Pure-C plugin must have qt_version=0 in ELF note (got 0x{qt_ver_enc:x})")
    if abi_ver != contract["abi_version"]:
        raise ValueError(f"ABI version mismatch: ELF={abi_ver}, contract={contract['abi_version']}")
    if ndk_major != contract["ndk_major"]:
        raise ValueError(f"NDK major mismatch: ELF=r{ndk_major}, contract=r{contract['ndk_major']}")
    if min_sdk == 0 or min_sdk > contract["min_sdk"]:
        raise ValueError(f"Invalid min_sdk={min_sdk} (host contract <={contract['min_sdk']})")

    dyn_sec = next((s for s in sections if s["type"] == SHT_DYNAMIC), None)
    dynsym_sec = next((s for s in sections if s["type"] == SHT_DYNSYM), None)
    verneed_sec = next((s for s in sections if s["type"] == SHT_GNU_VERNEED), None)
    versym_sec = next((s for s in sections if s["type"] == SHT_GNU_VERSYM), None)
    if not dyn_sec or not dynsym_sec:
        raise ValueError(f"Missing .dynamic or .dynsym in {so_path.name}")

    dynstr = sections[dyn_sec["link"]]
    allowed_needed = set(contract["allowed_dt_needed"])
    if is_qt_ui:
        allowed_needed |= set(contract.get("allowed_qt_ui_dt_needed", []))
    dt_needed = []
    ent_sz = dyn_sec["entsize"] or 16
    for pos in range(0, dyn_sec["size"], ent_sz):
        tag, val = struct.unpack_from("<QQ", data, dyn_sec["offset"] + pos)
        if tag == DT_NULL:
            break
        if tag == DT_NEEDED:
            dep = read_cstr(data, dynstr["offset"], dynstr["size"], val)
            dt_needed.append(dep)
            if dep not in allowed_needed:
                raise ValueError(f"Disallowed DT_NEEDED '{dep}' in {so_path.name} (tier={'qt-ui' if is_qt_ui else 'pure-c'})")

    verneed_map = parse_verneed_map(data, sections, verneed_sec)
    for lib_name, ver_name in verneed_map.values():
        if ver_name == "Qt_6_PRIVATE_API" or ver_name.endswith("_PRIVATE_API"):
            raise ValueError(f"Disallowed Qt private API version '{ver_name}' from '{lib_name}' in {so_path.name}")

    symstr = sections[dynsym_sec["link"]]
    sym_ent_sz = dynsym_sec["entsize"] or 24
    allowed_fe = set(contract["allowed_frontend_api_symbols"])
    if is_qt_ui:
        allowed_fe |= set(contract.get("allowed_qt_ui_frontend_api_symbols", []))
    forbidden_qt_frags = tuple(contract.get("forbidden_qt_private_symbols", []))
    exported = set()
    forbidden_fe = []
    forbidden_priv = []
    missing_host = []
    for sym_idx, pos in enumerate(range(0, dynsym_sec["size"], sym_ent_sz)):
        st_name, st_info, _other, st_shndx = struct.unpack_from("<IBBH", data, dynsym_sec["offset"] + pos)
        if st_name == 0:
            continue
        sym = read_cstr(data, symstr["offset"], symstr["size"], st_name)
        bind = st_info >> 4
        if st_shndx != SHN_UNDEF:
            if bind in (STB_GLOBAL, STB_WEAK):
                exported.add(sym)
        elif bind == STB_GLOBAL:
            if sym.startswith("obs_frontend_") and sym not in allowed_fe:
                forbidden_fe.append(sym)
            if is_qt_ui and any(frag in sym for frag in forbidden_qt_frags):
                forbidden_priv.append(sym)
            if host_symbols:
                ver_lib = ""
                if versym_sec and (sym_idx + 1) * 2 <= versym_sec["size"]:
                    v_idx = struct.unpack_from("<H", data, versym_sec["offset"] + sym_idx * 2)[0] & 0x7FFF
                    if v_idx in verneed_map:
                        ver_lib = verneed_map[v_idx][0]
                if ver_lib and ver_lib in host_symbols:
                    if sym not in host_symbols[ver_lib]:
                        missing_host.append(f"{sym} ({ver_lib})")
                elif sym.startswith("obs_frontend_") and "libobs-frontend-api.so" in host_symbols:
                    if sym not in host_symbols["libobs-frontend-api.so"]:
                        missing_host.append(f"{sym} (libobs-frontend-api.so)")
                elif (sym.startswith("obs_") or sym.startswith("gs_")) and "liblibobs.so" in host_symbols:
                    if sym not in host_symbols["liblibobs.so"] and sym not in host_symbols.get("libobs-frontend-api.so", set()):
                        missing_host.append(f"{sym} (liblibobs.so)")

    for req in ("obs_module_load", "obs_module_set_pointer", "obs_module_ver", "obs_android_plugin_abi_version"):
        if req not in exported:
            raise ValueError(f"Missing required exported symbol '{req}' in {so_path.name}")
    if forbidden_priv:
        raise ValueError("Plugin imports disallowed Qt private symbol(s): " + ", ".join(sorted(forbidden_priv)))
    if forbidden_fe:
        raise ValueError(
            "Plugin imports disallowed obs-frontend-api symbol(s): " + ", ".join(sorted(forbidden_fe))
        )
    if missing_host:
        raise ValueError("Host APK missing required symbol(s): " + ", ".join(missing_host[:5]))

    return {
        "abi_version": abi_ver,
        "tier": "qt-ui" if is_qt_ui else "pure-c",
        "qt_version": qt_version_str,
        "ndk_major": ndk_major,
        "min_sdk": min_sdk,
        "libobs_api_ver": libobs_api_ver,
        "min_align": min_align,
        "dt_needed": dt_needed,
        "binary_sha256": hashlib.sha256(data).hexdigest(),
    }


def write_zip_bytes(zf: ZipFile, arcname: str, payload: bytes):
    zi = ZipInfo(arcname)
    zi.date_time = (2026, 1, 1, 0, 0, 0)
    zi.compress_type = ZIP_DEFLATED
    zi.external_attr = 0o644 << 16
    zf.writestr(zi, payload)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=Path, required=True, help="Compiled arm64-v8a <module>.so")
    parser.add_argument("--data", type=Path, help="Plugin data/ directory (locale, .effect, manifest.json)")
    parser.add_argument("--manifest", type=Path, help="Explicit manifest.json (overrides data/manifest.json)")
    parser.add_argument("--output", type=Path, required=True, help="Output .obsplugin path")
    parser.add_argument("--contract", type=Path, default=DEFAULT_CONTRACT, help="android-plugin-abi.json path")
    parser.add_argument("--host-symbols", type=Path, help="Optional obs-plugin-host-symbols.txt static manifest")
    parser.add_argument("--module-name", help="Override module name (defaults to binary stem)")
    parser.add_argument("--display-name", help="Fallback display_name if manifest.json is generated")
    parser.add_argument("--plugin-id", help="Fallback reverse-DNS id if manifest.json is generated")
    parser.add_argument("--version", default="1.0.0", help="Fallback version if manifest.json is generated")
    parser.add_argument("--author", default="", help="Fallback author")
    parser.add_argument("--porter", default="", help="Android porter / packager name")
    parser.add_argument("--repository", default="", help="Fallback repository URL")
    args = parser.parse_args()

    if not args.binary.is_file():
        parser.exit(1, f"Missing binary: {args.binary}\n")
    if not args.contract.is_file():
        parser.exit(1, f"Missing ABI contract: {args.contract}\n")

    module = args.module_name or args.binary.stem
    if not MODULE_RE.fullmatch(module):
        parser.exit(1, f"Invalid module name '{module}' (allowed: ^[a-zA-Z0-9][a-zA-Z0-9_-]{{0,63}}$, no dots)\n")

    contract = json.loads(args.contract.read_text(encoding="utf-8"))
    host_sym_path = args.host_symbols or (args.contract.parent / "obs-plugin-host-symbols.txt")
    host_symbols = parse_host_symbol_manifest(host_sym_path) if host_sym_path.is_file() else None
    try:
        elf_info = inspect_elf(args.binary, contract, host_symbols)
    except (OSError, ValueError) as exc:
        parser.exit(1, f"FAIL: {exc}\n")

    manifest_src = args.manifest or (args.data / "manifest.json" if args.data else None)
    if manifest_src and manifest_src.is_file():
        manifest = json.loads(manifest_src.read_text(encoding="utf-8"))
    else:
        manifest = {
            "id": args.plugin_id or f"org.obsandroid.plugin.{module}",
            "name": module,
            "display_name": args.display_name or module,
            "version": args.version,
            "author": args.author,
            "description": "",
            "urls": {"repository": args.repository},
        }

    manifest.setdefault("id", args.plugin_id or f"org.obsandroid.plugin.{module}")
    manifest.setdefault("display_name", args.display_name or manifest.get("name") or module)
    manifest.setdefault("version", args.version)
    existing_porter = ""
    if isinstance(manifest.get("android"), dict):
        existing_porter = str(manifest["android"].get("porter") or "").strip()
    porter = args.porter.strip() or existing_porter or str(manifest.get("porter") or "").strip()
    android_meta = {
        "arch": "arm64-v8a",
        "tier": elf_info["tier"],
        "abi_version": elf_info["abi_version"],
        "ndk_major": elf_info["ndk_major"],
        "min_sdk": elf_info["min_sdk"],
        "binary_sha256": elf_info["binary_sha256"],
    }
    if elf_info["qt_version"]:
        android_meta["qt_version"] = elf_info["qt_version"]
    if porter:
        android_meta["porter"] = porter
    manifest["android"] = android_meta

    args.output.parent.mkdir(parents=True, exist_ok=True)
    with ZipFile(args.output, "w", compression=ZIP_DEFLATED) as zf:
        write_zip_bytes(zf, f"bin/arm64-v8a/{module}.so", args.binary.read_bytes())
        write_zip_bytes(zf, "data/manifest.json", (json.dumps(manifest, indent=2, ensure_ascii=False) + "\n").encode("utf-8"))
        if args.data and args.data.is_dir():
            for file in sorted(args.data.rglob("*")):
                if not file.is_file():
                    continue
                rel = file.relative_to(args.data).as_posix()
                if rel == "manifest.json":
                    continue
                if file.suffix == ".so":
                    parser.exit(1, f"FAIL: data/ must not contain .so files ({rel})\n")
                write_zip_bytes(zf, f"data/{rel}", file.read_bytes())

    pkg_sha = hashlib.sha256(args.output.read_bytes()).hexdigest()
    print(f"PASS: packaged {args.output}")
    print(f"  module:        {module}")
    print(f"  abi:           v{elf_info['abi_version']} ({elf_info['tier']}, NDK r{elf_info['ndk_major']}, p_align={elf_info['min_align']})")
    print(f"  DT_NEEDED:     {', '.join(elf_info['dt_needed'])}")
    print(f"  binary SHA256: {elf_info['binary_sha256']}")
    print(f"  pkg    SHA256: {pkg_sha}")


if __name__ == "__main__":
    main()
