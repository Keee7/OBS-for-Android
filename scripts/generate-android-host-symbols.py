#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Generate a static sorted host symbol manifest from Android host ELF libraries.

Used both during APK packaging (bundled at assets/obs-plugin-host-symbols.txt)
and during standalone Plugin SDK export (abi/obs-plugin-host-symbols.txt) so
install-time and pack-time validation share the exact same symbol table without
dlopen()-ing Qt libraries.
"""

from __future__ import annotations

import argparse
from pathlib import Path
import struct
import sys

HOST_MANIFEST_LIBS = (
    "liblibobs.so",
    "libobs-frontend-api.so",
    "libQt6Core_arm64-v8a.so",
    "libQt6Gui_arm64-v8a.so",
    "libQt6Widgets_arm64-v8a.so",
    "libQt6Network_arm64-v8a.so",
    "libQt6Svg_arm64-v8a.so",
    "libQt6Xml_arm64-v8a.so",
)

SHT_DYNSYM = 11
SHT_STRTAB = 3
SHN_UNDEF = 0
STB_GLOBAL = 1
STB_WEAK = 2


def read_cstr(blob: bytes, base: int, size: int, offset: int) -> str:
    if offset >= size:
        return ""
    end = blob.find(b"\x00", base + offset, base + size)
    if end < 0:
        end = base + size
    return blob[base + offset : end].decode("utf-8", errors="replace")


def extract_exported_symbols(so_path: Path) -> list[str]:
    data = so_path.read_bytes()
    if len(data) < 64 or data[:4] != b"\x7fELF" or data[4] != 2 or data[5] != 1:
        raise ValueError(f"Not an ELF64 LSB binary: {so_path}")

    shoff = struct.unpack_from("<Q", data, 40)[0]
    shentsize, shnum = struct.unpack_from("<HH", data, 58)
    sections: list[tuple[int, int, int, int, int]] = []
    for i in range(shnum):
        off = shoff + i * shentsize
        sh_type = struct.unpack_from("<I", data, off + 4)[0]
        sh_offset = struct.unpack_from("<Q", data, off + 24)[0]
        sh_size = struct.unpack_from("<Q", data, off + 32)[0]
        sh_link = struct.unpack_from("<I", data, off + 40)[0]
        sh_entsize = struct.unpack_from("<Q", data, off + 56)[0]
        sections.append((sh_type, sh_offset, sh_size, sh_link, sh_entsize))

    dynsym = next((s for s in sections if s[0] == SHT_DYNSYM), None)
    if dynsym is None:
        return []
    _, sym_off, sym_size, sym_link, sym_entsize = dynsym
    if sym_link >= len(sections) or sections[sym_link][0] != SHT_STRTAB:
        raise ValueError(f"Invalid .dynsym string table in {so_path}")
    _, str_off, str_size, _, _ = sections[sym_link]
    entsz = sym_entsize or 24

    exported: set[str] = set()
    pos = 0
    while pos + 24 <= sym_size:
        st_name = struct.unpack_from("<I", data, sym_off + pos)[0]
        st_info = data[sym_off + pos + 4]
        st_shndx = struct.unpack_from("<H", data, sym_off + pos + 6)[0]
        bind = st_info >> 4
        if st_name != 0 and st_shndx != SHN_UNDEF and bind in (STB_GLOBAL, STB_WEAK):
            name = read_cstr(data, str_off, str_size, st_name)
            if name:
                exported.add(name)
        pos += entsz
    return sorted(exported)


def generate_manifest(lib_dirs: list[Path], output: Path, qt_version: str) -> None:
    lines: list[str] = [f"# obs-android-host-symbols v1 qt={qt_version}"]
    total_syms = 0
    found_libs = 0
    for lib_name in HOST_MANIFEST_LIBS:
        so_path = next((d / lib_name for d in lib_dirs if (d / lib_name).is_file()), None)
        if so_path is None:
            raise FileNotFoundError(
                f"Required host library '{lib_name}' not found in: {', '.join(str(d) for d in lib_dirs)}"
            )
        syms = extract_exported_symbols(so_path)
        lines.append(f"@{lib_name}")
        lines.extend(syms)
        total_syms += len(syms)
        found_libs += 1

    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")
    print(f"Generated host symbol manifest: {output} ({found_libs} libs, {total_syms} symbols)", flush=True)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--lib-dir", type=Path, action="append", required=True,
                        help="Directory containing arm64-v8a host .so libraries (repeatable)")
    parser.add_argument("--qt-version", required=True, help="Host Qt version string (e.g. 6.12.0)")
    parser.add_argument("--output", type=Path, required=True, help="Output manifest text file")
    args = parser.parse_args()
    generate_manifest(args.lib_dir, args.output, args.qt_version)
    return 0


if __name__ == "__main__":
    sys.exit(main())
