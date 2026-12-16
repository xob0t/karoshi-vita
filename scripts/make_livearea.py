"""Generates the PS Vita LiveArea assets for Karoshi deterministically from the user's APK.

    python scripts/make_livearea.py --apk Karoshi+v1.2.9.apk --out build/livearea

Writes:
  <out>/icon0.png                        128x128 8-bit indexed PNG (mode 'P')
  <out>/livearea/contents/bg0.png        840x500 8-bit indexed PNG (mode 'P')
  <out>/livearea/contents/startup.png    280x158 8-bit indexed PNG (mode 'P')
  <out>/livearea/contents/template.xml   PS Vita LiveArea a1 template

All images are derived from the user's own Karoshi Android APK (v1.2.9) at build time
and are never committed to this repository.
"""

from __future__ import annotations

import argparse
import math
import os
import sys
import zipfile
from collections.abc import Sequence
from pathlib import Path

from PIL import Image

SCRIPT_DIR = Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

from make_trophies import GMS1Droid, compose_wide_banner, open_apk_image, read_apk_member  # noqa: E402

ROOT = SCRIPT_DIR.parent
DEFAULT_OUT_DIR = ROOT / "build" / "livearea"

ICON0_SIZE = (128, 128)
BG0_SIZE = (840, 500)
STARTUP_SIZE = (280, 158)

TEMPLATE_XML = """<?xml version="1.0" encoding="utf-8"?>

<livearea style="a1" format-ver="01.00" content-rev="1">
\t<livearea-background>
\t\t<image>bg0.png</image>
\t</livearea-background>

\t<gate>
\t\t<startup-image>startup.png</startup-image>
\t</gate>
</livearea>
"""


def _save_indexed_png(image: Image.Image, path: Path) -> None:
    """Save an image as a Vita-compliant 8-bit indexed PNG (mode 'P', adaptive <=256-color palette)."""
    path.parent.mkdir(parents=True, exist_ok=True)
    indexed = image.convert("RGB").convert("P", palette=Image.Palette.ADAPTIVE, colors=256)
    part = path.with_name(f"{path.name}.{os.getpid()}.part")
    indexed.save(part, format="PNG", optimize=True)
    os.replace(part, path)


def _write_text_if_changed(path: Path, text: str) -> None:
    data = text.encode("utf-8")
    if path.is_file() and path.read_bytes() == data:
        return
    path.parent.mkdir(parents=True, exist_ok=True)
    part = path.with_name(f"{path.name}.{os.getpid()}.part")
    part.write_bytes(data)
    os.replace(part, path)


def compose_icon0(apk_icon: Image.Image) -> Image.Image:
    """128x128 bubble icon from Karoshi's Android app icon."""
    return apk_icon.convert("RGB").resize(ICON0_SIZE, Image.Resampling.LANCZOS)


def compose_bg0(bg_normal: Image.Image) -> Image.Image:
    """840x500 LiveArea background from bg_normal (480x272) at crisp 2x integer pixel scale with subtle vignette."""
    tw, th = BG0_SIZE
    # 480x272 * 2 = 960x544 -> razor-sharp 2x integer pixel blocks, then crop cleanly to 840x500
    scaled = bg_normal.convert("RGB").resize((bg_normal.width * 2, bg_normal.height * 2), Image.Resampling.NEAREST)
    left = (scaled.width - tw) // 2
    # Slightly bias vertical crop downward so the cityscape silhouette sits nicely behind the LiveArea gate
    top = min(scaled.height - th, max(0, (scaled.height - th) // 2 + 10))
    cropped = scaled.crop((left, top, left + tw, top + th))

    # Build a smooth radial vignette mask at 1/10 resolution and upscale bilinearly
    mw, mh = 84, 50
    mask = Image.new("L", (mw, mh), 0)
    mpix = mask.load()
    cx, cy = (mw - 1) / 2.0, (mh - 1) / 2.0
    for y in range(mh):
        ny = (y - cy) / (mh * 0.5)
        for x in range(mw):
            nx = (x - cx) / (mw * 0.5)
            dist = math.hypot(nx * 0.85, ny * 0.95)
            # Keep center bright; gently darken edges/corners (up to ~34% navy shade)
            shade = max(0.0, min(1.0, (dist - 0.32) / 0.95))
            mpix[x, y] = round((shade**1.6) * 92)
    mask_full = mask.resize(BG0_SIZE, Image.Resampling.BILINEAR)
    navy_overlay = Image.new("RGB", BG0_SIZE, (8, 12, 30))
    return Image.composite(navy_overlay, cropped, mask_full)


def compose_startup(bg_normal: Image.Image, wide_logo: Image.Image) -> Image.Image:
    """280x158 LiveArea startup gate image from wide_logo.png seamlessly blended over bg_normal."""
    return compose_wide_banner(bg_normal, wide_logo, STARTUP_SIZE).convert("RGB")


def build_livearea(apk_path: Path, out_dir: Path = DEFAULT_OUT_DIR) -> list[Path]:
    if not apk_path.is_file():
        raise FileNotFoundError(f"APK not found: {apk_path}")

    with zipfile.ZipFile(apk_path, "r") as zf:
        droid = GMS1Droid(read_apk_member(zf, "assets/game.droid"))
        bg_normal = droid.background("bg_normal")
        wide_logo = open_apk_image(zf, "assets/wide_logo.png")
        apk_icon = open_apk_image(zf, "res/drawable-xhdpi/icon.png", "res/drawable/icon.png", "assets/main_logo2.png")

    contents_dir = out_dir / "livearea" / "contents"
    icon0_path = out_dir / "icon0.png"
    bg0_path = contents_dir / "bg0.png"
    startup_path = contents_dir / "startup.png"
    template_path = contents_dir / "template.xml"

    _save_indexed_png(compose_icon0(apk_icon), icon0_path)
    _save_indexed_png(compose_bg0(bg_normal), bg0_path)
    _save_indexed_png(compose_startup(bg_normal, wide_logo), startup_path)
    _write_text_if_changed(template_path, TEMPLATE_XML)

    print(f"LiveArea assets written to {out_dir}")
    for path in (icon0_path, bg0_path, startup_path):
        with Image.open(path) as img:
            print(f"  {path}: {img.size[0]}x{img.size[1]} mode={img.mode} ({path.stat().st_size:,} bytes)")
    print(f"  {template_path}: ({template_path.stat().st_size:,} bytes)")
    return [icon0_path, bg0_path, startup_path, template_path]


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Generate PS Vita LiveArea assets for Karoshi from APK.")
    parser.add_argument("--apk", type=Path, required=True, help="Path to Karoshi Android APK (v1.2.9)")
    parser.add_argument("--out", type=Path, default=DEFAULT_OUT_DIR, help="Output directory (default: build/livearea)")
    args = parser.parse_args(argv)
    try:
        build_livearea(args.apk, args.out)
    except (OSError, ValueError, zipfile.BadZipFile) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
