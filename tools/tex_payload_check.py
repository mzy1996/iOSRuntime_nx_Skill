#!/usr/bin/env python3
"""Validate a dumped compressed-texture payload (ZI_DUMP_TEXRAW) offline.

The port's ETC1/PVRTC decoders are being replaced; this script distinguishes a
bad *payload* from a bad *decoder* without running anything.

For ETC1 and PVRTC the block header carries two colours. Real artwork has
smoothly varying block colours, while a garbled payload produces random ones,
so the mean absolute colour delta between consecutive blocks is a cheap,
decisive indicator (0-31 per channel).

Usage: python tools/tex_payload_check.py <raw_8c00_1024x1024_524288.bin> [...]
"""
import struct
import sys


def block_colours(data, fmt):
    """Yield (r, g, b) tuples for the per-block colours stored in the header."""
    for off in range(0, len(data) - 8, 8):
        if fmt == "8c00":  # ETC1: two 4:4:4 subblock colours in the high word
            hi = struct.unpack_from(">I", data, off)[0]
            yield ((hi >> 28) & 0xF, (hi >> 24) & 0xF, (hi >> 20) & 0xF)
            yield ((hi >> 16) & 0xF, (hi >> 12) & 0xF, (hi >> 8) & 0xF)
        else:  # PVRTC: colour A and B are the two low 16-bit words
            a, b = struct.unpack_from("<2H", data, off + 4)
            for c in (a, b):
                yield ((c >> 10) & 31, (c >> 5) & 31, c & 31)


def main():
    for path in sys.argv[1:]:
        with open(path, "rb") as f:
            data = f.read()
        fmt = "8c00" if "8c00" in path else "8c02"
        cols = list(block_colours(data, fmt))
        if len(cols) < 2:
            print(f"{path}: too small")
            continue
        delta = sum(
            sum(abs(cols[i][k] - cols[i - 1][k]) for k in range(3)) / 3.0
            for i in range(1, len(cols))
        ) / (len(cols) - 1)
        print(f"{path}: blocks={len(data) // 8} colours={len(cols)} mean delta={delta:.2f}")
        print("  -> coherent artwork" if delta < 8.0 else "  -> looks like noise")


if __name__ == "__main__":
    main()
