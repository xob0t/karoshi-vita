# PS Vita Trophies

Karoshi on PS Vita ships a local PS Vita trophy set (`KRSH00001_00`, `large` policy: 1 Platinum + 18 trophies, 975 points) built deterministically from the user's APK by `scripts/make_trophies.py` and driven at runtime by `loader/loader/karoshi_trophies.c`.

## Requirements on PS Vita

- **PS Vita on retail firmware (HENkaku / Ensō)**: install the [NoTrpDrm](https://github.com/Rinnegatamante/NoTrpDrm) taiHEN plugin under `*main` in `ur0:tai/config.txt` and reboot.
  - NoTrpDrm disables the firmware's NP communication-signature check and `TROPHY.TRP` signature check so unsigned homebrew trophy packs work.
  - **NoNpDrm is not a substitute** — it does not patch trophy signature checks.
  - Without NoTrpDrm, trophy setup fails gracefully (`0x8055160c` / `0x80551617`) and disables trophies for the session so gameplay continues unaffected.
- **Vita3K**: accepts unsigned trophy packs directly with no plugin required.
- **Local-only / PSN caution**: homebrew trophy sets are not registered on Sony's servers. Treat them as local-only and do not sync a console containing homebrew trophy databases with a live PlayStation Network account.

## Trophy List (19 Trophies, 975 Points)

Karoshi Android v1.2.9 defines 20 achievement slots (`1..20`); slots `1` (*I Do Want These Awesome Features*) and `2` (*Social Suicide*) were defunct OpenFeint/social stubs already disabled in the original APK. All 18 active achievements (`3..20`) are mapped to PS Vita trophies (`001..018`) alongside the Platinum trophy (`000`, unlocked automatically by the PS Vita firmware once `001..018` are earned).

Total point budget: **1 Platinum (0) + 8 Gold (720) + 7 Silver (210) + 3 Bronze (45) = 975 points** (within Sony's `large` policy budget of 950–1,050 points).

| Trophy ID | Ach ID | Grade | Points | Name | Description |
|---:|---:|:---:|---:|---|---|
| `000` | `0` | Platinum | 0 | Master of Karoshi | Unlock all other trophies in Karoshi. |
| `001` | `3` | Bronze | 15 | Dammit, I Survived | Restart a level. |
| `002` | `4` | Gold | 90 | Reinkaroshi | Restart 50 times. |
| `003` | `5` | Bronze | 15 | Hammer Time | Get hit by a hammer. |
| `004` | `6` | Bronze | 15 | Pop Idle | Stick on a pair of headphones. |
| `005` | `7` | Silver | 30 | Unlock Karoshi Ware | Collect 10 coins in Story Mode. |
| `006` | `8` | Silver | 30 | You are almost rich now | Collect 15 coins in Story Mode. |
| `007` | `9` | Gold | 90 | You are so rich! | Collect all 20 coins in Story Mode. |
| `008` | `10` | Gold | 90 | Laser Sunglasses | Avoid the Boss's lasers in Level 50. |
| `009` | `11` | Gold | 90 | Or Survive Trying | Complete Level 41. |
| `010` | `12` | Gold | 90 | They lived happily ever after | Finish Story Mode. |
| `011` | `13` | Silver | 30 | Score 10 | Reach a score of 10 in Karoshi Ware. |
| `012` | `14` | Gold | 90 | Score 50 | Reach a score of 50 in Karoshi Ware. |
| `013` | `15` | Gold | 90 | Score 100 | Reach a score of 100 in Karoshi Ware. |
| `014` | `16` | Silver | 30 | Karoshi One Hundred | Kill yourself 100 times. |
| `015` | `17` | Gold | 90 | Karoshi One Thousand | Kill yourself 1000 times. |
| `016` | `18` | Silver | 30 | I'm My Own Boss | Avoid your boss in Level 18. |
| `017` | `19` | Silver | 30 | I've Got a Crush on You | Flatten Mrs. Karoshi. |
| `018` | `20` | Silver | 30 | Girl Power | Take control of Mrs. Karoshi. |

**Keep IDs stable once shipped:** the PS Vita trophy database indexes unlocks by integer `id` (`0..127`). `trophies.lock` pins the NP Comm ID, point budget, XML/TSV SHA-256 hashes, and every `(trophy_id, ach_id, grade, frame, name)` row so IDs never drift across builds.

## Artwork & Build-Time Generation

No proprietary APK artwork or PNG files are committed to this repository. At build time, `scripts/make_trophies.py` reads the user's Karoshi APK directly and generates all trophy art into `build/trophies/`:

- **`TROP001.PNG`..`TROP018.PNG` (240×240 RGBA)**: extracted from `sprAchievement_icons` (frames `3..20`, 32×32 pixel art) inside `assets/game.droid`, upscaled 6× with nearest-neighbor resampling (192×192) and framed in a crisp grade-tinted pixel border.
- **`TROP000.PNG` (240×240 RGBA)**: composed from `res/drawable-xhdpi/icon.png` inside a platinum-silver frame.
- **`ICON0.PNG` (320×176 RGBA)**: composed from `assets/wide_logo.png` over a seamlessly matched sky gradient.

## Runtime Integration

1. **Build outputs packed into the VPK**:
   - `sce_sys/trophy/KRSH00001_00/TROPHY.TRP` — unencrypted Sony v2 PS Vita trophy archive.
   - `trophies.tsv` — tab-separated runtime table (`<trophy_id>\t<ach_id>\t<grade>\t<name>`) consumed by `loader/loader/karoshi_trophies.c`.
2. **Disabling trophies**:
   - Set `trophies=0` in `yyl.cfg` (`ux0:data/gms/karoshi/yyl.cfg`) to skip trophy initialization and unlock calls entirely.

## Building & Verifying Locally

```powershell
# Build TROPHY.TRP + trophies.tsv and verify against trophies.lock
python scripts/make_trophies.py build --apk Karoshi+v1.2.9.apk --out build/trophies

# Verify TRP binary header/SHA-1, SFM XML, point budget, PNG dimensions, and Sony psp2pubcmd.exe (when installed)
python scripts/make_trophies.py verify --trp build/trophies/TROPHY.TRP

# Inspect entries inside TROPHY.TRP
python scripts/make_trophies.py dump build/trophies/TROPHY.TRP
```
