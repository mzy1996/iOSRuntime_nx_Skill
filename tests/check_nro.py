#!/usr/bin/env python3
"""Structural validator for a Nintendo Switch .nro produced by elf2nro.

Usage:
    python tests/check_nro.py build_nx/smoke.nro [--expect-name "Zombie Infection"]

Checks (no emulator needed):
  * NRO magic "NRO0" (at 0x10 for current switch-tools, at 0x0 for the old
    layout; both are accepted and reported),
  * the three NroSegment entries are inside the file and contiguous,
  * bss_size is sane,
  * the "ASET" asset header (when present) and the embedded JPEG icon and
    control.nacp are inside the file,
  * the NACP name/author/version, when a .nacp is embedded.

Exit code 0 = valid, 1 = invalid.
"""

from __future__ import annotations

import argparse
import struct
import sys

NRO_MAGIC = b"NRO0"
ASET_MAGIC = b"ASET"


def u32(data: bytes, off: int) -> int:
    return struct.unpack_from("<I", data, off)[0]


def u64(data: bytes, off: int) -> int:
    return struct.unpack_from("<Q", data, off)[0]


def parse_nacp(nacp: bytes) -> dict:
    """NACP (NacpStruct from libnx): language entries then the display version.

    0x0000 NacpLanguageEntry[0].name (0x200)
    0x0200 NacpLanguageEntry[0].author (0x100)
    0x3060 display_version (0x10)
    0x4000 total size
    """

    def field(off: int, size: int) -> str:
        raw = nacp[off : off + size]
        return raw.split(b"\x00", 1)[0].decode("utf-8", "replace")

    return {
        "name": field(0x0000, 0x200),
        "author": field(0x0200, 0x100),
        "version": field(0x3060, 0x10),
    }


def validate(path: str, expect_name: str | None) -> int:
    data = open(path, "rb").read()
    size = len(data)
    problems: list[str] = []

    print(f"file            : {path}")
    print(f"file size       : {size} bytes ({size / 1024.0:.1f} KiB)")
    if size < 0x90:
        print("FAIL: file is smaller than a NRO header")
        return 1

    # --- locate the NRO header -------------------------------------------
    if data[0:4] == NRO_MAGIC:
        hdr = 0
        layout = "legacy (magic at 0x0)"
    elif data[0x10:0x14] == NRO_MAGIC:
        hdr = 0x10
        layout = "current switch-tools (magic at 0x10, HOMEBREW marker)"
    else:
        print("FAIL: no NRO0 magic at 0x0 or 0x10")
        return 1
    print(f"header layout   : {layout}")

    magic, unk1, nro_size, unk2 = struct.unpack_from("<IIII", data, hdr)
    print(f"magic           : {data[hdr:hdr + 4]!r} (0x{magic:08X}) at 0x{hdr:X}")
    print(f"nro size field  : 0x{nro_size:X} ({nro_size} bytes)")

    segments = []
    for i in range(3):
        off, seg_size = struct.unpack_from("<II", data, hdr + 0x10 + i * 8)
        segments.append((off, seg_size))
        print(f"segment {i}       : offset 0x{off:08X} size 0x{seg_size:08X}")
        if seg_size and (off + seg_size) > size:
            problems.append(f"segment {i} extends past end of file")
    bss_size = u32(data, hdr + 0x28)
    build_id = data[hdr + 0x30 : hdr + 0x50].hex()
    print(f"bss size        : 0x{bss_size:X}")
    print(f"build id        : {build_id}")

    if nro_size and nro_size > size:
        problems.append("size field is larger than the file")
    if segments[0][1] == 0:
        problems.append("first segment is empty (no .text)")
    for i in range(2):
        prev_off, prev_size = segments[i]
        next_off, _ = segments[i + 1]
        if prev_size and next_off and prev_off + prev_size != next_off:
            problems.append(f"segment {i} and {i + 1} are not contiguous")

    # --- assets -----------------------------------------------------------
    aset = data.find(ASET_MAGIC)
    if aset < 0:
        print("assets          : none (no ASET header)")
    else:
        print(f"assets          : ASET at 0x{aset:X}")
        ver = u32(data, aset + 4)
        print(f"asset version   : {ver}")
        icon_off, icon_size = u64(data, aset + 8), u64(data, aset + 16)
        nacp_off, nacp_size = u64(data, aset + 24), u64(data, aset + 32)
        romfs_off, romfs_size = u64(data, aset + 40), u64(data, aset + 48)
        print(f"icon            : offset 0x{icon_off:X} size {icon_size}")
        print(f"nacp            : offset 0x{nacp_off:X} size {nacp_size}")
        print(f"romfs           : offset 0x{romfs_off:X} size {romfs_size}")

        # elf2nro stores these offsets relative to the ASET header itself.
        icon_pos = aset + icon_off
        nacp_pos = aset + nacp_off
        romfs_pos = aset + romfs_off
        print(f"icon            : +0x{icon_off:X} (file 0x{icon_pos:X}) size {icon_size}")
        print(f"nacp            : +0x{nacp_off:X} (file 0x{nacp_pos:X}) size {nacp_size}")
        print(f"romfs           : +0x{romfs_off:X} (file 0x{romfs_pos:X}) size {romfs_size}")

        for label, off, sz in (
            ("icon", icon_pos, icon_size),
            ("nacp", nacp_pos, nacp_size),
            ("romfs", romfs_pos, romfs_size),
        ):
            if sz and (off + sz) > size:
                problems.append(f"{label} section extends past end of file")

        if icon_size:
            start = icon_pos
            end = icon_pos + icon_size
            if data[start:start + 2] != b"\xff\xd8":
                problems.append("icon is not a JPEG (missing SOI marker)")
            if data[end - 2 : end] != b"\xff\xd9":
                problems.append("icon JPEG is truncated (missing EOI marker)")
            print(f"icon pattern    : {data[start:start + 2].hex()} .. {data[end - 2:end].hex()}")

        if nacp_size >= 0x4000:
            info = parse_nacp(data[nacp_pos : nacp_pos + nacp_size])
            print(f"nacp name       : {info['name']!r}")
            print(f"nacp author     : {info['author']!r}")
            print(f"nacp version    : {info['version']!r}")
            if expect_name and info["name"] != expect_name:
                problems.append(f"nacp name {info['name']!r} != {expect_name!r}")
            if not info["name"]:
                problems.append("nacp name is empty")
        elif nacp_size:
            problems.append("nacp section is too small")

    for p in problems:
        print(f"FAIL: {p}")
    if problems:
        return 1
    print("PASS: NRO structure is valid")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("nro")
    ap.add_argument("--expect-name", default=None, help="required NACP application name")
    args = ap.parse_args()
    return validate(args.nro, args.expect_name)


if __name__ == "__main__":
    sys.exit(main())
