#!/usr/bin/env python3
"""Extract a Nintendo Switch NRO icon from an iOS .ipa / .app bundle.

Preference order (best artwork first):
  1. <ipa root>/iTunesArtwork          (App Store artwork, usually 512x512 JPEG)
  2. <app>/Icon.png, Icon@2x.png, Icon-*.png, Default-*.png, iTunesArtwork
  3. any PNG/JPEG in the bundle whose name contains "icon"

iOS bundles frequently use Apple's CgBI ("crushed") PNG variant, which PIL
cannot open; those are decoded by tools/cgbi_png.py. The result is written as a
256x256 JPEG (the format the Switch NRO icon asset uses).

Usage:
  python tools/extract_icon.py <input.ipa|app_dir> <out.jpg> [--size 256]
"""
import os
import sys
import zipfile

from PIL import Image

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from cgbi_png import decode_cgbi  # noqa: E402


def candidates_from_dir(root):
    """Return icon candidates, best first.

    The App Store artwork (iTunesArtwork, normally a 512x512 JPEG) is the same
    artwork the console should show; screenshots (ProcessFolder/) and launch
    images (Default-*) are only used when nothing better exists. """
    artwork, icons, fallback = [], [], []
    for base, dirs, files in os.walk(root):
        dirs[:] = [d for d in dirs if d.lower() not in ("processfolder", "screenshots")]
        for f in files:
            low = f.lower()
            path = os.path.join(base, f)
            if not low.endswith((".png", ".jpg", ".jpeg", "")):
                continue
            if low == "itunesartwork":
                artwork.append(path)
            elif low.startswith(("icon@", "icon-", "icon.")) or low == "icon.png":
                icons.append(path)
            elif low.startswith("default-") or low in ("icon.png",):
                fallback.append(path)
    def area(p):
        try:
            with Image.open(p) as im:
                return im.size[0] * im.size[1]
        except Exception:
            return 0
    artwork.sort(key=area, reverse=True)
    icons.sort(key=area, reverse=True)
    fallback.sort(key=area, reverse=True)
    return artwork + icons + fallback


def load_any(path):
    try:
        im = Image.open(path)
        im.load()
        return im
    except Exception:
        try:
            return decode_cgbi(path)
        except Exception:
            return None


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 1
    src, dst = sys.argv[1], sys.argv[2]
    size = 256
    if "--size" in sys.argv:
        size = int(sys.argv[sys.argv.index("--size") + 1])

    tmpdir = None
    if zipfile.is_zipfile(src):
        tmpdir = os.path.join(os.path.dirname(os.path.abspath(dst)) or ".", "_ipa_icon_tmp")
        os.makedirs(tmpdir, exist_ok=True)
        with zipfile.ZipFile(src) as z:
            z.extractall(tmpdir)
        root = tmpdir
    elif os.path.isdir(src):
        root = src
    else:
        print(f"not an .ipa or directory: {src}")
        return 1

    best = None
    best_size = 0
    for path in candidates_from_dir(root):
        im = load_any(path)
        if not im:
            continue
        w, h = im.size
        if w * h > best_size:
            best, best_size = im, w * h
        if w >= size and h >= size:
            best = im
            break
    if best is None:
        print("no usable icon found")
        return 1

    img = best.convert("RGB")
    # centre-crop to a square, then scale
    w, h = img.size
    side = min(w, h)
    img = img.crop(((w - side) // 2, (h - side) // 2, (w + side) // 2, (h + side) // 2))
    img = img.resize((size, size), Image.LANCZOS)
    os.makedirs(os.path.dirname(os.path.abspath(dst)), exist_ok=True)
    img.save(dst, quality=94, subsampling=0, optimize=True)
    print(f"icon: {best.size} -> {size}x{size} {dst} ({os.path.getsize(dst)} bytes)")
    if tmpdir:
        import shutil
        shutil.rmtree(tmpdir, ignore_errors=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
