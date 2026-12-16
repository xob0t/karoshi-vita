#!/usr/bin/env python3
"""Prepare a clean, Vita-optimized `game.apk` from Karoshi (Android v1.2.9).

Reads the original Android APK, patches `assets/game.droid` via `patch_droid.py`,
strips unused ABIs, `libopenal.so`, `classes.dex`, ad SDKs, Win8 leftovers, and
Android Java UI resources, and writes an uncompressed (`ZIP_STORED`) APK for
instant zero-decompression I/O and MP3 streaming on PS Vita.
"""

from __future__ import annotations

import argparse
import sys
import zipfile
from pathlib import Path
from typing import Any

# Support both `python scripts/prepare_apk.py` and `from scripts.prepare_apk import ...`
_SCRIPT_DIR = Path(__file__).resolve().parent
if str(_SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(_SCRIPT_DIR))

from patch_droid import patch_droid_bytes, verify_droid  # noqa: E402

# Exact allowlist of entries needed by YoYo Loader + Karoshi on PS Vita
KEEP_ENTRIES: tuple[str, ...] = (
    "AndroidManifest.xml",
    "lib/armeabi-v7a/libyoyo.so",
    "assets/game.droid",
    "assets/splash.png",
    "res/raw/mp3_sndmusic.mp3",
    "res/raw/mp3_sndmusic_bonus.mp3",
    "res/raw/mp3_sndmusic_menu.mp3",
)

# Deterministic timestamp for reproducible builds
FIXED_ZIP_DATE = (2026, 1, 1, 0, 0, 0)


def prepare_apk(
    input_apk: Path,
    output_apk: Path,
    *,
    verify: bool = True,
) -> dict[str, Any]:
    """Build a patched, stripped, ZIP_STORED Vita APK from `input_apk`."""
    if not input_apk.is_file():
        raise FileNotFoundError(f"Input APK not found: {input_apk}")

    orig_apk_size = input_apk.stat().st_size
    output_apk.parent.mkdir(parents=True, exist_ok=True)
    tmp_apk = output_apk.with_suffix(output_apk.suffix + ".tmp")

    kept_stats: list[dict[str, Any]] = []
    stripped_count = 0
    stripped_bytes = 0

    with zipfile.ZipFile(input_apk, "r") as zin:
        src_names = set(zin.namelist())
        missing = [name for name in KEEP_ENTRIES if name not in src_names]
        if missing:
            raise ValueError(f"Input APK missing required entries: {missing}")

        for info in zin.infolist():
            if info.filename not in KEEP_ENTRIES:
                stripped_count += 1
                stripped_bytes += info.compress_size

        with zipfile.ZipFile(tmp_apk, "w", compression=zipfile.ZIP_STORED) as zout:
            for name in KEEP_ENTRIES:
                raw = zin.read(name)
                if name == "assets/game.droid":
                    raw = patch_droid_bytes(raw, verify=verify)

                zi = zipfile.ZipInfo(filename=name, date_time=FIXED_ZIP_DATE)
                zi.compress_type = zipfile.ZIP_STORED
                zi.external_attr = 0o644 << 16
                zout.writestr(zi, raw, compress_type=zipfile.ZIP_STORED)
                kept_stats.append({
                    "filename": name,
                    "size": len(raw),
                    "compress_type": zipfile.ZIP_STORED,
                })

    # Verify output archive integrity before moving into place
    with zipfile.ZipFile(tmp_apk, "r") as zcheck:
        bad = zcheck.testzip()
        if bad is not None:
            tmp_apk.unlink(missing_ok=True)
            raise RuntimeError(f"Output APK CRC check failed on entry: {bad}")
        out_infos = {zi.filename: zi for zi in zcheck.infolist()}
        if tuple(out_infos.keys()) != KEEP_ENTRIES:
            tmp_apk.unlink(missing_ok=True)
            raise RuntimeError(
                f"Output APK entry list mismatch: {list(out_infos.keys())}"
            )
        for name in KEEP_ENTRIES:
            if out_infos[name].compress_type != zipfile.ZIP_STORED:
                tmp_apk.unlink(missing_ok=True)
                raise RuntimeError(f"Entry {name} is not ZIP_STORED")
        if verify:
            verify_droid(zcheck.read("assets/game.droid"))

    tmp_apk.replace(output_apk)
    out_apk_size = output_apk.stat().st_size

    return {
        "input_apk": str(input_apk),
        "output_apk": str(output_apk),
        "input_size": orig_apk_size,
        "output_size": out_apk_size,
        "kept": kept_stats,
        "stripped_count": stripped_count,
        "stripped_compressed_bytes": stripped_bytes,
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Patch game.droid and strip Karoshi APK for PS Vita."
    )
    parser.add_argument("input_apk", type=Path, help="Path to original Karoshi+v1.2.9.apk")
    parser.add_argument("output_apk", type=Path, help="Path to write Vita game.apk")
    parser.add_argument(
        "--no-verify",
        action="store_true",
        help="Skip full game.droid verification (not recommended)",
    )
    args = parser.parse_args(argv)

    summary = prepare_apk(args.input_apk, args.output_apk, verify=not args.no_verify)

    print(f"Prepared Vita APK: {summary['output_apk']}")
    print(
        f"  Input size : {summary['input_size'] / (1024 * 1024):.2f} MiB "
        f"({summary['input_size']:,} bytes)"
    )
    print(
        f"  Output size: {summary['output_size'] / (1024 * 1024):.2f} MiB "
        f"({summary['output_size']:,} bytes, all ZIP_STORED)"
    )
    print(f"  Stripped   : {summary['stripped_count']} unused entries")
    print("  Kept entries:")
    for item in summary["kept"]:
        print(f"    - {item['filename']:34s} {item['size']:10,d} bytes (STORED)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
