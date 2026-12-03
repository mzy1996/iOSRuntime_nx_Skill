#!/usr/bin/env python3
"""Decode an Apple CgBI ("crushed") PNG to a normal image.

CgBI files differ from standard PNG in three ways:
  * a `CgBI` chunk appears before IHDR,
  * the IDAT stream is raw deflate (no zlib header/adler),
  * the pixel data is BGRA with premultiplied alpha instead of RGBA.

Usage: python tools/cgbi_png.py <input> <output.png>
"""
import struct
import sys
import zlib

from PIL import Image


def read_chunks(data):
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError("not a PNG")
    off = 8
    out = []
    while off + 8 <= len(data):
        length, ctype = struct.unpack_from(">I4s", data, off)
        body = data[off + 8:off + 8 + length]
        out.append((ctype, body))
        off += 12 + length
        if ctype == b"IEND":
            break
    return out


def paeth(a, b, c):
    p = a + b - c
    pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    if pb <= pc:
        return b
    return c


def unfilter(raw, width, height, bpp):
    stride = width * bpp
    out = bytearray(stride * height)
    prev = bytearray(stride)
    pos = 0
    for y in range(height):
        ftype = raw[pos]
        pos += 1
        line = bytearray(raw[pos:pos + stride])
        pos += stride
        for x in range(stride):
            left = line[x - bpp] if x >= bpp else 0
            up = prev[x]
            upleft = prev[x - bpp] if x >= bpp else 0
            if ftype == 0:
                pass
            elif ftype == 1:
                line[x] = (line[x] + left) & 0xFF
            elif ftype == 2:
                line[x] = (line[x] + up) & 0xFF
            elif ftype == 3:
                line[x] = (line[x] + ((left + up) >> 1)) & 0xFF
            elif ftype == 4:
                line[x] = (line[x] + paeth(left, up, upleft)) & 0xFF
            else:
                raise ValueError(f"bad filter {ftype}")
        out[y * stride:(y + 1) * stride] = line
        prev = line
    return bytes(out)


def decode_cgbi(path):
    data = open(path, "rb").read()
    chunks = read_chunks(data)
    if not any(c[0] == b"CgBI" for c in chunks):
        return Image.open(path)
    ihdr = next(body for ctype, body in chunks if ctype == b"IHDR")
    width, height, depth, color, comp, filt, interlace = struct.unpack(">IIBBBBB", ihdr)
    if depth != 8 or interlace != 0:
        raise ValueError(f"unsupported CgBI (depth={depth} interlace={interlace})")
    bpp = {6: 4, 2: 3}[color]
    idat = b"".join(body for ctype, body in chunks if ctype == b"IDAT")
    raw = zlib.decompressobj(-15).decompress(idat)
    pixels = unfilter(raw, width, height, bpp)
    # CgBI stores BGRA (premultiplied); swap to RGBA.
    out = bytearray(pixels)
    for i in range(0, len(out), bpp):
        out[i], out[i + 2] = out[i + 2], out[i]
    mode = "RGBA" if bpp == 4 else "RGB"
    return Image.frombytes(mode, (width, height), bytes(out))


def main():
    src, dst = sys.argv[1], sys.argv[2]
    img = decode_cgbi(src)
    if img.mode == "RGBA" and dst.lower().endswith((".jpg", ".jpeg")):
        bg = Image.new("RGB", img.size, (16, 18, 24))
        bg.paste(img, mask=img.split()[-1])
        img = bg
    img.save(dst)
    print(f"{src}: {img.size} {img.mode} -> {dst}")


if __name__ == "__main__":
    main()
