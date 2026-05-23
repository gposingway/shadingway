#!/usr/bin/env python3
# ---------------------------------------------------------------------------
# Lucide icon atlas baker
# ---------------------------------------------------------------------------
#
# Reads SVGs from third_party/lucide/icons/, rasterizes each to 24x24 RGBA,
# packs them into a single horizontal-strip atlas, and emits the
# committed-to-git header src/overlay/icons_data.h.
#
# The output header is the source of truth for builds - this script is
# only run when the icon set changes (e.g. a new slug is added to the
# ICONS list below). prepare.bat invokes the script as a soft-fail step
# so contributors who don't touch icons don't need cairosvg installed.
#
# Requirements:
#     Python 3.8+
#     pip install resvg-py Pillow
#
# resvg-py is a Rust-backed SVG renderer that ships as a self-contained
# wheel with no external native deps (unlike cairosvg, which needs a
# matching libcairo on the system). When the script can't import it,
# we print a clear message and exit non-zero so prepare.bat can skip
# cleanly without breaking the build.
#
# Usage:
#     python tools/bake_icons.py            # bake using cached SVGs
#     python tools/bake_icons.py --refresh  # re-fetch SVGs from upstream first
# ---------------------------------------------------------------------------

from __future__ import annotations

import argparse
import os
import re
import sys
import textwrap
import urllib.request
from pathlib import Path

# ---------------------------------------------------------------------------
# Inventory.
#
# Order matters - atlas slot index = position in this list.
# kAtlasSlots controls the strip width; padded with empty cells past len(ICONS).
# Adding an icon: append to ICONS, run the script, commit the regenerated header.
# ---------------------------------------------------------------------------

ICONS = [
    "chevron-down",
    "chevron-up",
    "chevron-right",
    "settings",
    "chart-bar",
    "chart-spline",
    "hard-drive-download",
    "hard-drive-upload",
    "rotate-ccw",
    "info",
    "triangle-alert",
    "x",
    "play",
    "pause",
    "square",
    "lock",
    "lock-open",
]

ATLAS_SLOTS = 32
ICON_SIZE_PX = 14

# Map slug -> C++ enum identifier.  Strip dashes and PascalCase the rest so the
# enum reads naturally (chevron-down -> ChevronDown, hard-drive-download ->
# HardDriveDownload, lock-open -> LockOpen).
def slug_to_enum(slug: str) -> str:
    return "".join(part.capitalize() for part in slug.split("-"))


# ---------------------------------------------------------------------------
# Paths.
# ---------------------------------------------------------------------------

REPO_ROOT     = Path(__file__).resolve().parents[1]
ICON_DIR      = REPO_ROOT / "third_party" / "lucide" / "icons"
HEADER_OUT    = REPO_ROOT / "src" / "overlay" / "icons_data.h"
LUCIDE_RAW    = "https://raw.githubusercontent.com/lucide-icons/lucide/main/icons/{slug}.svg"


# ---------------------------------------------------------------------------
# SVG fetching (only when --refresh).
# ---------------------------------------------------------------------------

def fetch_svgs(slugs: list[str]) -> None:
    ICON_DIR.mkdir(parents=True, exist_ok=True)
    for slug in slugs:
        url = LUCIDE_RAW.format(slug=slug)
        dst = ICON_DIR / f"{slug}.svg"
        try:
            with urllib.request.urlopen(url, timeout=15) as resp:
                data = resp.read()
        except Exception as e:
            sys.exit(f"[bake_icons] FAIL fetching {slug}: {e}")
        if not data.lstrip().startswith(b"<svg"):
            sys.exit(f"[bake_icons] FAIL {slug}: response is not an SVG (got {data[:60]!r})")
        dst.write_bytes(data)
        print(f"[bake_icons]   refreshed {slug} ({len(data)} bytes)")


# ---------------------------------------------------------------------------
# Rasterization.
#
# Lucide SVGs use stroke="currentColor" and fill="none". We force the stroke
# to white (#FFFFFF) before rasterizing so the atlas can be tinted at render
# time via ImGui's `tint_col` argument - a single atlas serves any theme.
# Alpha is preserved automatically by cairosvg's rendering.
# ---------------------------------------------------------------------------

CURRENT_COLOR_RE = re.compile(r'currentColor', re.IGNORECASE)

def svg_to_rgba(svg_path: Path, size_px: int) -> bytes:
    try:
        import resvg_py
    except ImportError:
        sys.exit(textwrap.dedent("""
            [bake_icons] resvg-py is not installed.
              pip install resvg-py Pillow
            See the script docstring for details.
        """).strip())
    from io import BytesIO
    try:
        from PIL import Image
    except ImportError:
        sys.exit("[bake_icons] Pillow is not installed.\n  pip install Pillow")

    raw_svg = svg_path.read_text(encoding="utf-8")
    # Pin the stroke color so the rasterizer doesn't render against an
    # undefined `currentColor` (resvg treats it as black by default).
    patched = CURRENT_COLOR_RE.sub("#FFFFFF", raw_svg)

    # resvg_py.svg_to_bytes returns a list of int (one per byte of the
    # rendered PNG). Wrap to bytes for PIL.
    png_int_list = resvg_py.svg_to_bytes(
        svg_string=patched,
        width=size_px,
        height=size_px,
    )
    png_bytes = bytes(png_int_list)
    img = Image.open(BytesIO(png_bytes)).convert("RGBA")
    if img.size != (size_px, size_px):
        img = img.resize((size_px, size_px), Image.LANCZOS)
    return img.tobytes()  # row-major RGBA8


# ---------------------------------------------------------------------------
# Atlas packing + header emission.
# ---------------------------------------------------------------------------

def build_atlas(slugs: list[str], slots: int, size_px: int) -> bytes:
    if len(slugs) > slots:
        sys.exit(f"[bake_icons] {len(slugs)} icons but only {slots} atlas slots - bump ATLAS_SLOTS")

    atlas_w = size_px * slots
    atlas_h = size_px
    atlas = bytearray(atlas_w * atlas_h * 4)  # zeroed = fully transparent black

    for col, slug in enumerate(slugs):
        svg_path = ICON_DIR / f"{slug}.svg"
        if not svg_path.exists():
            sys.exit(f"[bake_icons] missing SVG for slug '{slug}'. Run with --refresh, or check the slug name.")
        pixels = svg_to_rgba(svg_path, size_px)
        # Copy each row into the correct horizontal position in the atlas.
        for y in range(size_px):
            src_off = y * size_px * 4
            dst_off = (y * atlas_w + col * size_px) * 4
            atlas[dst_off:dst_off + size_px * 4] = pixels[src_off:src_off + size_px * 4]
        print(f"[bake_icons]   packed {slug} into slot {col}")

    return bytes(atlas)


def emit_header(out_path: Path, atlas: bytes, slugs: list[str], slots: int, size_px: int) -> None:
    """Emit the icons_data.h header. Each line starts at column 0 so the
    output reads as a normal C++ header (no leftover indentation from
    f-string templating)."""
    atlas_w = size_px * slots
    atlas_h = size_px
    out: list[str] = []

    out.append("// ---------------------------------------------")
    out.append("// icons_data.h - generated by tools/bake_icons.py.")
    out.append("//")
    out.append("// Sprite atlas of Lucide icons (https://lucide.dev), rasterized to")
    out.append(f"// {size_px} x {size_px} RGBA8 each, white-on-transparent so the runtime can")
    out.append("// tint via ImGui::ImageButton's tint_col argument.")
    out.append("//")
    out.append(f"// Atlas layout: a single horizontal strip of {slots} slots ({size_px} px wide")
    out.append(f"// each, total {atlas_w} x {atlas_h}). Slot index = enum value below. Slots")
    out.append("// past `Count` are blank (transparent) and reserved for future icons.")
    out.append("//")
    out.append("// **Do not hand-edit.** Re-bake by adding a slug to ICONS in")
    out.append("// tools/bake_icons.py and running `python tools/bake_icons.py`.")
    out.append("//")
    out.append("// License: Lucide is ISC (with some Feather-derived icons under MIT).")
    out.append("// See third_party/lucide/LICENSE and ATTRIBUTION.md.")
    out.append("// ---------------------------------------------")
    out.append("#pragma once")
    out.append("")
    out.append("#include <cstdint>")
    out.append("")
    out.append("namespace lw::overlay::icons_data {")
    out.append("")
    out.append(f"constexpr int kAtlasW   = {atlas_w};")
    out.append(f"constexpr int kAtlasH   = {atlas_h};")
    out.append(f"constexpr int kIconSize = {size_px};")
    out.append(f"constexpr int kSlots    = {slots};")
    out.append("")
    out.append("enum Icon {")
    for i, slug in enumerate(slugs):
        out.append(f"    {slug_to_enum(slug):<22} = {i:>3},  // \"{slug}\"")
    out.append(f"    Count                  = {len(slugs):>3},")
    out.append(f"    ReservedSlots          = {slots:>3},")
    out.append("};")
    out.append("")

    # Per-icon UV ranges as constexpr arrays. v0/v1 are constants for the
    # single-row atlas, but emit them so the header is self-contained.
    u0 = ", ".join(f"{i}.0f / {slots}.0f" for i in range(len(slugs)))
    u1 = ", ".join(f"{i + 1}.0f / {slots}.0f" for i in range(len(slugs)))
    out.append(f"constexpr float kU0[Count] = {{ {u0} }};")
    out.append(f"constexpr float kU1[Count] = {{ {u1} }};")
    out.append("constexpr float kV0 = 0.0f;")
    out.append("constexpr float kV1 = 1.0f;")
    out.append("")
    out.append(f"// RGBA8, row-major, {atlas_w} x {atlas_h} = {len(atlas)} bytes.")
    out.append(f"constexpr uint8_t kAtlasRGBA[{len(atlas)}] = {{")
    bpl = 16  # bytes per line for readability
    for i in range(0, len(atlas), bpl):
        chunk = atlas[i:i + bpl]
        out.append("    " + ", ".join(f"0x{b:02x}" for b in chunk) + ",")
    out.append("};")
    out.append("")
    out.append("}  // namespace lw::overlay::icons_data")
    out.append("")  # trailing newline

    text = "\n".join(out)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(text, encoding="utf-8", newline="\n")
    print(f"[bake_icons] wrote {out_path} ({len(text):,} chars; {len(atlas):,} bytes of pixel data)")


def main() -> int:
    parser = argparse.ArgumentParser(description="Bake Lucide icons into an atlas header.")
    parser.add_argument("--refresh", action="store_true",
                         help="Re-download SVGs from upstream before baking.")
    args = parser.parse_args()

    print(f"[bake_icons] {len(ICONS)} icons, {ATLAS_SLOTS} atlas slots, {ICON_SIZE_PX}px each")

    if args.refresh:
        print("[bake_icons] refreshing SVG sources from upstream…")
        fetch_svgs(ICONS)

    atlas = build_atlas(ICONS, ATLAS_SLOTS, ICON_SIZE_PX)
    emit_header(HEADER_OUT, atlas, ICONS, ATLAS_SLOTS, ICON_SIZE_PX)
    print("[bake_icons] OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
