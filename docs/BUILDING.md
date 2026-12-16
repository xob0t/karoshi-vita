# Building from Source

This repository contains no copyrighted game files, binaries, or artwork. You must supply your own legal copy of the **Karoshi Android APK (v1.2.9)** (`com.yoyogames.droidkaroshi`).

## Prerequisites

- [uv](https://docs.astral.sh/uv/) (manages Python, CMake, and Python dependencies from `pyproject.toml`)
- Git
- MinGW `mingw32-make` on `PATH` (Windows, no WSL required) or `make` (Linux)
- Pre-installed softfp VitaSDK (`C:/vitasdk-softfp` on Windows or `$VITASDK` on Linux) with required softfp libraries (`vitaGL`, `openal-soft`, `mpg123`, `vitaShaRK`, `SceShaccCgExt`, `mathneon`, `zlib`)
- Your own `Karoshi+v1.2.9.apk`

## Full VPK Build

From the repository root:

```powershell
# Build Karoshi.vpk + patched build/game.apk
uv run build.py --no-deps "Karoshi+v1.2.9.apk"

# Optional: embed game.apk inside Karoshi.vpk as app0:game.apk (single-VPK / Vita3K install)
uv run build.py --no-deps --bundle-apk "Karoshi+v1.2.9.apk"

# Check SDK/library/asset readiness without building
uv run build.py --check "Karoshi+v1.2.9.apk"
```

`build.py` verifies the softfp VitaSDK and required libraries are present without modifying the SDK (use `--sdk PATH` to point at a custom softfp VitaSDK location, or `--no-game-apk` to rebuild only `Karoshi.vpk`).

Every build artifact is written into `build/` (git-ignored):

1. **Game data patching (`scripts/patch_droid.py`, `scripts/prepare_apk.py`)**: patches `assets/game.droid` for PS Vita controls, menu navigation, and Vita-friendly UI, and writes the stripped, uncompressed `build/game.apk`.
2. **LiveArea art (`scripts/make_livearea.py`)**: extracts `bg_normal` from `assets/game.droid` alongside `assets/wide_logo.png` and `res/drawable-xhdpi/icon.png` to generate Vita-compliant 8-bit indexed PNGs (`icon0.png`, `bg0.png`, `startup.png`) and `template.xml` into `build/livearea/`.
3. **PS Vita trophies (`scripts/make_trophies.py`)**: builds `build/trophies/TROPHY.TRP` (`KRSH00001_00`, 19 trophies, 975 pts) and `build/trophies/trophies.tsv`, verified against `trophies.lock`.
4. **PS Vita loader & VPK (`loader/`)**: compiles the YoYo Loader Vita executable (`eboot.bin`) and packages `Karoshi.vpk` (Title ID `KRSH00001`).

## Standalone Asset & Trophy Commands

You can also run and verify the LiveArea and Trophy pipelines independently without rebuilding the C loader:

```powershell
# Generate LiveArea 8-bit indexed PNGs + template.xml
python scripts/make_livearea.py --apk Karoshi+v1.2.9.apk --out build/livearea

# Generate TROPHY.TRP + trophies.tsv and verify against trophies.lock
python scripts/make_trophies.py build --apk Karoshi+v1.2.9.apk --out build/trophies

# Verify TROPHY.TRP (runs Sony psp2pubcmd.exe automatically if installed)
python scripts/make_trophies.py verify --trp build/trophies/TROPHY.TRP
```

If you intentionally update trophy metadata during development (never renumber shipped IDs), pass `--update-lock` to `scripts/make_trophies.py build`.

## Installing on PS Vita

1. Install required plugins on your Vita: `kubridge`, `FdFix`, and `libshacccg.suprx`.
2. For PS Vita trophies on retail firmware, install [NoTrpDrm](https://github.com/Rinnegatamante/NoTrpDrm) under `*main` in `ur0:tai/config.txt` and reboot (see [docs/trophies.md](trophies.md)).
3. Copy `build/Karoshi.vpk` (`KRSH00001`) to `ux0:VPK/` and install it with VitaShell.
4. Copy `build/game.apk` to `ux0:data/gms/karoshi/game.apk` (skip this step if you built with `--bundle-apk`, which embeds `app0:game.apk` inside `Karoshi.vpk`).

## Legal Notice

All proprietary game data, audio, and artwork (including LiveArea bubbles, backgrounds, startup banners, and trophy icons) are extracted and composed locally at build time from the user's own APK into `build/`. No copyrighted APK assets are ever committed to this repository.
