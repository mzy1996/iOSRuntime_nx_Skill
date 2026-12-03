#!/usr/bin/env python3
"""Generate game/zombieinfection/assets/icon.jpg (256x256 JPEG) for the NRO.

The icon is meant to be resampled from the game's artwork, but the extracted
bundle's Icon.png / Default-Landscape.png are fully transparent (the IPA
extraction produced empty images) and iTunesArtwork is absent, so this script
draws a deterministic biohazard icon in the game's palette instead.  It still
accepts --source: if a non-empty PNG/JPEG is given it is resampled and used.

Usage:
    work\\.venv\\Scripts\\python.exe game/zombieinfection/assets/make_icon.py
    ... make_icon.py --source path/to/art.png
"""

from __future__ import annotations

import argparse
import math
import os

from PIL import Image, ImageDraw, ImageFile

ImageFile.LOAD_TRUNCATED_IMAGES = True

SIZE = 256
SS = 4  # supersampling factor
BG_TOP = (14, 30, 16)
BG_BOTTOM = (2, 6, 3)
GREEN = (124, 252, 0)
DARK = (6, 14, 6)


def average_alpha(im: Image.Image) -> float:
    if im.mode != "RGBA":
        im = im.convert("RGBA")
    hist = im.getchannel("A").histogram()
    total = sum(hist)
    return sum(i * h for i, h in enumerate(hist)) / (total * 255.0) if total else 0.0


def load_source(path: str) -> Image.Image | None:
    if not path or not os.path.exists(path):
        return None
    try:
        im = Image.open(path)
        im.load()
    except OSError:
        # Truncated PNGs only decode partially; try the lenient path once more.
        try:
            im = Image.open(path)
            im.load()
        except OSError:
            return None
    if average_alpha(im) < 0.02:
        print("icon: %s is blank/transparent, ignoring" % path)
        return None
    return im.convert("RGB")


def draw_biohazard(img: Image.Image) -> None:
    """Draw a biohazard symbol centred on img (square, supersampled)."""
    w, h = img.size
    cx, cy = w / 2.0, h / 2.0
    R = w * 0.46

    # Background gradient.
    px = img.load()
    for y in range(h):
        t = y / max(1, h - 1)
        col = tuple(int(BG_TOP[i] + (BG_BOTTOM[i] - BG_TOP[i]) * t) for i in range(3))
        for x in range(w):
            px[x, y] = col

    d = ImageDraw.Draw(img)

    # Soft green halo behind the symbol so it reads at 256x256.
    for r in range(int(R * 1.15), 0, -max(1, w // 220)):
        a = 1.0 - (r / (R * 1.15))
        col = (int(10 + 26 * a), int(20 + 60 * a), int(12 + 26 * a))
        d.ellipse([cx - r, cy - r, cx + r, cy + r], fill=col)

    ring_w = int(R * 0.13)
    ring_r = R * 0.82
    # Three arcs with gaps: 120 degrees apart, each 78 degrees long.
    for k in range(3):
        start = 90 + k * 120 + 21
        d.arc(
            [cx - ring_r, cy - ring_r, cx + ring_r, cy + ring_r],
            start=start,
            end=start + 78,
            fill=GREEN,
            width=ring_w,
        )

    # Three inner circles offset by 60 degrees from the arcs.
    r_small = R * 0.235
    dist = R * 0.47
    for k in range(3):
        ang = math.radians(90 + k * 120 + 60)
        ox = cx + math.cos(ang) * dist
        oy = cy - math.sin(ang) * dist
        d.ellipse([ox - r_small, oy - r_small, ox + r_small, oy + r_small], fill=GREEN)

    # Centre circle.
    r_centre = R * 0.19
    d.ellipse(
        [cx - r_centre, cy - r_centre, cx + r_centre, cy + r_centre], fill=GREEN
    )

    # Dark outline around the symbol improves contrast on the home menu.
    d.ellipse([cx - R, cy - R, cx + R, cy + R], outline=DARK, width=max(2, w // 128))


def build(source: str | None, out_path: str) -> None:
    art = load_source(source) if source else None
    if art is not None:
        side = min(art.size)
        left = (art.size[0] - side) // 2
        top = (art.size[1] - side) // 2
        icon = art.crop((left, top, left + side, top + side)).resize(
            (SIZE, SIZE), Image.LANCZOS
        )
        print("icon: resampled %s" % source)
    else:
        big = Image.new("RGB", (SIZE * SS, SIZE * SS), BG_BOTTOM)
        draw_biohazard(big)
        icon = big.resize((SIZE, SIZE), Image.LANCZOS)
        print("icon: generated biohazard artwork (no usable source art)")

    icon.save(out_path, "JPEG", quality=95, optimize=True)
    print("icon: wrote %s (%d bytes)" % (out_path, os.path.getsize(out_path)))


def main() -> None:
    here = os.path.dirname(os.path.abspath(__file__))
    root = os.path.abspath(os.path.join(here, "..", "..", ".."))
    default_out = os.path.join(here, "icon.jpg")
    default_source = os.path.join(
        root, "work", "app", "Payload", "ZombieInfectioniPadUS.app", "Icon.png"
    )
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--source", default=default_source, help="source artwork")
    ap.add_argument("--out", default=default_out, help="output JPEG path")
    args = ap.parse_args()
    build(args.source, args.out)


if __name__ == "__main__":
    main()
