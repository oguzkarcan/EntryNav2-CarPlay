#!/usr/bin/env python3
"""Generate clean-room procedural CarPlay OEM home-screen icons (120, 180, 256 px).

Pure Python 3 standard library (no Pillow/cairo/libpng). Renders a crisp,
full-bleed BMW-inspired geometric blue/white quadrant roundel inside a dark
metallic bezel so iOS applies its native CarPlay rounded-square icon mask
cleanly with zero extracted proprietary assets.

Usage:
    python3 scripts/gen_oem_icons.py              # writes src/platform/oem_icon_data.cpp
    python3 scripts/gen_oem_icons.py --check      # exits 0 iff committed file matches
"""

import argparse
import math
import os
import struct
import sys
import zlib

SIZES = (120, 180, 256)


def _clamp01(v):
    if v <= 0.0:
        return 0.0
    if v >= 1.0:
        return 1.0
    return v


def _smoothstep(edge0, edge1, x):
    t = _clamp01((x - edge0) / (edge1 - edge0))
    return t * t * (3.0 - 2.0 * t)


def _lerp(a, b, t):
    return a + (b - a) * t


def _mix_rgb(c0, c1, t):
    return (
        _lerp(c0[0], c1[0], t),
        _lerp(c0[1], c1[1], t),
        _lerp(c0[2], c1[2], t),
    )


def _sample_pixel(nx, ny, aa):
    """Evaluate one normalized coordinate (nx, ny in [-1, 1]) -> (r, g, b) in [0, 1]."""
    # Full-bleed dark metallic background (subtle vertical gradient + soft radial vignette).
    bg_top = (0.145, 0.165, 0.195)
    bg_bot = (0.055, 0.065, 0.085)
    bg = _mix_rgb(bg_top, bg_bot, _clamp01((ny + 1.0) * 0.5))

    r = math.hypot(nx, ny)
    col = bg

    # Soft drop shadow under the outer bezel.
    shadow_r = math.hypot(nx, ny - 0.035)
    shadow_alpha = (1.0 - _smoothstep(0.72, 0.88, shadow_r)) * 0.45
    col = _mix_rgb(col, (0.0, 0.0, 0.0), shadow_alpha)

    # Outer metallic silver/chrome rim: radius [0.715, 0.775]
    outer_disc = 1.0 - _smoothstep(0.775 - aa, 0.775 + aa, r)
    if outer_disc > 0.0:
        # Subtle angled metallic sheen across the outer chrome bezel.
        sheen = _clamp01(0.5 - 0.35 * nx - 0.50 * ny)
        chrome_lo = (0.42, 0.46, 0.51)
        chrome_hi = (0.93, 0.95, 0.98)
        rim_col = _mix_rgb(chrome_lo, chrome_hi, sheen)
        col = _mix_rgb(col, rim_col, outer_disc)

    # Dark bezel ring: radius [0.515, 0.725]
    bezel_disc = 1.0 - _smoothstep(0.725 - aa, 0.725 + aa, r)
    if bezel_disc > 0.0:
        # Satin black with subtle top sheen.
        bezel_sheen = _clamp01(0.28 - 0.25 * ny)
        bezel_col = _mix_rgb((0.04, 0.045, 0.055), (0.18, 0.20, 0.23), bezel_sheen)
        col = _mix_rgb(col, bezel_col, bezel_disc)

    # Inner silver ring separating bezel from quadrants: radius [0.485, 0.525]
    inner_ring = 1.0 - _smoothstep(0.525 - aa, 0.525 + aa, r)
    if inner_ring > 0.0:
        sheen = _clamp01(0.5 + 0.30 * nx - 0.45 * ny)
        inner_chrome = _mix_rgb((0.48, 0.52, 0.57), (0.92, 0.95, 0.98), sheen)
        col = _mix_rgb(col, inner_chrome, inner_ring)

    # Inner four-quadrant roundel: radius [0, 0.490]
    quad_disc = 1.0 - _smoothstep(0.490 - aa, 0.490 + aa, r)
    if quad_disc > 0.0:
        # Top-left (nx < 0, ny < 0) and bottom-right (nx > 0, ny > 0) = Bavarian blue;
        # Top-right and bottom-left = crisp silver-white.
        # Soft anti-aliased transition across x=0 and y=0 with thin chrome crossbars.
        blue_tl_br = (nx < 0.0 and ny < 0.0) or (nx > 0.0 and ny > 0.0)
        # Smooth quadrant highlight so it reads as glossy enamel.
        gloss = _clamp01(0.45 - 0.35 * ny - 0.20 * nx)
        bav_blue = _mix_rgb((0.055, 0.340, 0.740), (0.160, 0.490, 0.900), gloss)
        bav_white = _mix_rgb((0.865, 0.885, 0.910), (0.985, 0.992, 1.000), gloss)
        q_col = bav_blue if blue_tl_br else bav_white

        # Crisp thin metallic divider lines along the horizontal and vertical axes.
        axis_d = min(abs(nx), abs(ny))
        bar_half = 0.017
        bar_cov = 1.0 - _smoothstep(bar_half - aa, bar_half + aa, axis_d)
        bar_col = _mix_rgb((0.55, 0.59, 0.64), (0.86, 0.89, 0.93), gloss)
        q_col = _mix_rgb(q_col, bar_col, bar_cov)

        col = _mix_rgb(col, q_col, quad_disc)

    return col


def render_rgb_png(size):
    """Render an opaque RGB PNG of size x size with 2x2 supersampling."""
    aa = 2.0 / float(size)
    raw = bytearray()
    inv = 2.0 / float(size)
    offsets = (-0.25, 0.25)

    for y in range(size):
        raw.append(0)  # PNG filter type 0 (None)
        for x in range(size):
            sr = sg = sb = 0.0
            for oy in offsets:
                ny = (y + 0.5 + oy) * inv - 1.0
                for ox in offsets:
                    nx = (x + 0.5 + ox) * inv - 1.0
                    cr, cg, cb = _sample_pixel(nx, ny, aa)
                    sr += cr
                    sg += cg
                    sb += cb
            raw.append(min(255, max(0, int(sr * 0.25 * 255.0 + 0.5))))
            raw.append(min(255, max(0, int(sg * 0.25 * 255.0 + 0.5))))
            raw.append(min(255, max(0, int(sb * 0.25 * 255.0 + 0.5))))

    def chunk(tag, payload):
        crc = zlib.crc32(tag + payload) & 0xFFFFFFFF
        return struct.pack(">I", len(payload)) + tag + payload + struct.pack(">I", crc)

    ihdr = struct.pack(">IIBBBBB", size, size, 8, 2, 0, 0, 0)  # 8-bit RGB
    idat = zlib.compress(bytes(raw), 9)
    return (
        b"\x89PNG\r\n\x1a\n"
        + chunk(b"IHDR", ihdr)
        + chunk(b"IDAT", idat)
        + chunk(b"IEND", b"")
    )


def format_cpp(pngs):
    lines = [
        "// Auto-generated by scripts/gen_oem_icons.py -- DO NOT EDIT BY HAND.",
        "// Clean-room procedural CarPlay OEM roundel icons (120x120, 180x180, 256x256 RGB PNG).",
        "",
        "#include <stddef.h>",
        "#include <stdint.h>",
        "",
        "namespace carplay {",
        "namespace platform {",
        "namespace detail {",
        "",
    ]
    for size, data in pngs:
        lines.append("extern const uint8_t kDefaultOemIcon%d[%u] = {" % (size, len(data)))
        for i in range(0, len(data), 16):
            row = ", ".join("0x%02xU" % b for b in data[i : i + 16])
            comma = "," if i + 16 < len(data) else ""
            lines.append("    %s%s" % (row, comma))
        lines.append("};")
        lines.append("extern const size_t kDefaultOemIcon%dSize = sizeof(kDefaultOemIcon%d);" % (size, size))
        lines.append("")
    lines.extend([
        "}  // namespace detail",
        "}  // namespace platform",
        "}  // namespace carplay",
        "",
    ])
    return "\n".join(lines)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true", help="Verify generated output matches file on disk")
    parser.add_argument(
        "--out",
        default="src/platform/oem_icon_data.cpp",
        help="Output C++ source path relative to repo root",
    )
    args = parser.parse_args()

    repo_root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    out_path = args.out if os.path.isabs(args.out) else os.path.join(repo_root, args.out)

    pngs = [(s, render_rgb_png(s)) for s in SIZES]
    total_bytes = sum(len(d) for _, d in pngs)
    content = format_cpp(pngs)

    if args.check:
        if not os.path.exists(out_path):
            sys.stderr.write("missing generated file: %s\n" % out_path)
            return 1
        with open(out_path, "r", encoding="utf-8") as f:
            existing = f.read()
        if existing != content:
            sys.stderr.write("generated file out of date: %s (run scripts/gen_oem_icons.py)\n" % out_path)
            return 1
        print("oem_icon_data.cpp OK (%d bytes total across %s)" % (total_bytes, SIZES))
        return 0

    with open(out_path, "w", encoding="utf-8", newline="\n") as f:
        f.write(content)
    print(
        "wrote %s (%d bytes total: %s)"
        % (out_path, total_bytes, ", ".join("%dx%d=%dB" % (s, s, len(d)) for s, d in pngs))
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
