# karoshi-vita

PS Vita port of **Karoshi** (*Mr. Karoshi / 過労死さん*) by Jesse Venbrux, running the **Android v1.2.9** release (`com.yoyogames.droidkaroshi`) via [YoYo Loader Vita](https://github.com/Rinnegatamante/yoyoloader_vita).

- **Title ID**: `KRSH00001`
- **NP Comm ID**: `KRSH00001_00` (19 PS Vita trophies, 975 pts)

> **Legal Notice:** No copyrighted game files, binaries, or artwork are included in this repository. All game data, LiveArea graphics, and trophy icons are extracted and generated locally at build time from your own legal copy of **Karoshi Android v1.2.9** (`Karoshi+v1.2.9.apk`).

## Requirements on PS Vita

1. Install `kubridge`, `FdFix`, and `libshacccg.suprx`.
2. For native **PS Vita Trophies** on retail firmware (HENkaku / Ensō), install [NoTrpDrm](https://github.com/Rinnegatamante/NoTrpDrm) under `*main` in `ur0:tai/config.txt` and reboot.
   - Without NoTrpDrm, trophies are automatically disabled for the session and the game plays normally.
   - On Vita3K, trophies work out of the box with no plugin required.
   - See [docs/trophies.md](docs/trophies.md) for the full 19-trophy list and details.

## Controls

Karoshi runs in native physical-gamepad mode on PS Vita (no on-screen touch clutter):

| PS Vita Input | Action |
|---|---|
| **D-Pad / Left Stick** | Move left / right & navigate menus |
| **Cross (×)** | Jump / Confirm / Advance cutscene & next level |
| **Circle (○)** | Back / Quit level to Level Select |
| **L + R** (hold both) | Restart current level |
| **Select** | Quick Restart (single-button shortcut for `L + R`) |
| **Triangle (△)** | Drop the giant triangle in Level 47 |
| **Start** | Pause (press any other button, e.g. Cross, to resume) |

## Configuration (`yyl.cfg`)

Optional runtime settings live in `ux0:data/gms/karoshi/yyl.cfg`:

| Option | Default | Description |
|---|---|---|
| `trophies` | `1` | Set `trophies=0` to disable PS Vita trophy initialization and unlocks. |
| `logging` | `1` | Set `logging=0` to disable runtime logging. |
| `debugMode` | `0` | Set `debugMode=1` for verbose loader/trophy diagnostic logs. |

## PS Vita Trophies

All 18 active in-game achievements plus a Platinum trophy (**Master of Karoshi**) are mapped to a Sony-compliant v2 PS Vita trophy set (`KRSH00001_00`, `large` policy, 975 points) with crisp nearest-neighbor pixel-art icons extracted directly from your APK.

See [docs/trophies.md](docs/trophies.md) for the complete trophy table, `NoTrpDrm` setup, and verification commands.

## Building from Source

Requires [uv](https://docs.astral.sh/uv/), Git, MinGW `mingw32-make` (Windows) or `make` (Linux), and your own `Karoshi+v1.2.9.apk`:

```powershell
uv run build.py --no-deps "Karoshi+v1.2.9.apk"
```

This produces `build/Karoshi.vpk` and the patched `build/game.apk`. Install `Karoshi.vpk` and copy `build/game.apk` to `ux0:data/gms/karoshi/game.apk` (or pass `--bundle-apk` to embed `game.apk` directly inside `Karoshi.vpk` for single-VPK / Vita3K installs).

See [docs/BUILDING.md](docs/BUILDING.md) for full build instructions, VitaSDK prerequisites, and standalone LiveArea/Trophy generation commands.

## Acknowledgements

- **Jesse Venbrux** and **Jake Almond** for creating Karoshi and its music, and **YoYo Games** for the Android release.
- **Rinnegatamante** for [YoYo Loader Vita](https://github.com/Rinnegatamante/yoyoloader_vita), [vitaGL](https://github.com/Rinnegatamante/vitaGL), [vitaShaRK](https://github.com/Rinnegatamante/vitaShaRK), and [NoTrpDrm](https://github.com/Rinnegatamante/NoTrpDrm).
- **TheFloW** for `kubridge`, `FdFix`, and VitaShell.
- The **VitaSDK** team and **Team Molecule** for HENkaku and Ensō.

## License

Licensed under the GNU General Public License v3.0. Proprietary APK assets remain the property of their respective copyright holders and are never distributed in this repository.
