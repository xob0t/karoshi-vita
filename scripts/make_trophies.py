"""PS Vita trophy pack (TROPHY.TRP v2) builder, verifier, and lock tool for Karoshi.

    python scripts/make_trophies.py build --apk Karoshi+v1.2.9.apk --out build/trophies [--update-lock]
    python scripts/make_trophies.py verify --trp build/trophies/TROPHY.TRP [--no-pubcmd]
    python scripts/make_trophies.py dump build/trophies/TROPHY.TRP [--extract DIR]

All trophy icons and banners are extracted and composed deterministically at build time from the user's
Karoshi Android APK (v1.2.9) and are never committed to this repository. Stable trophy IDs, achievement
mappings, grades, and XML hashes live in the committed `trophies.lock` file so shipped PS Vita trophy
databases never shift.
"""

from __future__ import annotations

import argparse
import hashlib
import io
import os
import re
import shutil
import struct
import subprocess
import sys
import xml.etree.ElementTree as ET
import zipfile
from collections.abc import Sequence
from dataclasses import dataclass
from pathlib import Path, PurePosixPath, PureWindowsPath

from PIL import Image, ImageDraw

ROOT = Path(__file__).resolve().parents[1]

NP_COMM_ID = "KRSH00001_00"
TITLE_ID = "KRSH00001"
POLICY = "large"
VERSION = "01.00"
PARENTAL_LEVEL = 0
TITLE = "Karoshi"
DETAIL = "Trophies for Karoshi."
DEFAULT_LOCK_FILE = ROOT / "trophies.lock"
DEFAULT_OUT_DIR = ROOT / "build" / "trophies"

TRP_MAGIC = 0xDCA24D00
TRP_VERSION = 2
TRP_HEADER_SIZE = 64
TRP_ENTRY_SIZE = 64
TRP_ALIGN = 16
TRP_HEADER_FMT = ">IIQIII20s16s"
TRP_ENTRY_FMT = ">32sQQI12s"

UNSIGNED_SIGNATURE = "<!--Sce-Np-Trophy-Signature: " + ("x" * 320) + "-->\n"

MAX_TROPHIES = 128
MAX_NAME_BYTES = 127
MAX_DETAIL_BYTES = 1023
ICON0_SIZE = (320, 176)
TROPHY_ICON_SIZE = (240, 240)

NP_COMM_ID_RE = re.compile(r"^[A-Z0-9]{9}_\d\d$")
RETAIL_PREFIXES = ("NPWR",)
GRADE_POINTS = {"P": 0, "B": 15, "S": 30, "G": 90}
POLICY_POINTS = {"large": (950, 1050), "small": (285, 315), "freemium": (15, 315)}

_PUBCMD_CANDIDATES = (
    Path(r"C:\Program Files (x86)\SCE\PSP2\Tools\Publishing Tools\bin\psp2pubcmd.exe"),
    Path(r"C:\Program Files\SCE\PSP2\Tools\Publishing Tools\bin\psp2pubcmd.exe"),
)

# Grade frame palettes: (bg_top, bg_bottom, outer_frame, inner_frame, accent)
_GRADE_PALETTES: dict[str, tuple[tuple[int, int, int], ...]] = {
    "P": ((18, 28, 46), (12, 18, 34), (212, 234, 248), (114, 158, 196), (244, 250, 255)),
    "G": ((22, 30, 56), (13, 18, 36), (236, 188, 66), (164, 122, 38), (255, 224, 128)),
    "S": ((20, 28, 52), (12, 18, 34), (200, 210, 224), (124, 136, 154), (236, 242, 250)),
    "B": ((22, 26, 48), (14, 16, 32), (214, 140, 84), (146, 86, 48), (240, 178, 126)),
}


class TrophyError(ValueError):
    pass


@dataclass(frozen=True)
class TrophySpec:
    id: int
    ach_id: int
    grade: str
    name: str
    detail: str
    frame: int | None  # sprAchievement_icons frame index (None for Platinum)
    hidden: bool = False


# 19 Trophies (1 Platinum + 8 Gold + 7 Silver + 3 Bronze = 975 points, Sony 'large' budget 950..1050).
# Order and IDs are locked in trophies.lock — never renumber shipped IDs.
KAROSHI_TROPHIES: tuple[TrophySpec, ...] = (
    TrophySpec(0, 0, "P", "Master of Karoshi", "Unlock all other trophies in Karoshi.", None),
    TrophySpec(1, 3, "B", "Dammit, I Survived", "Restart a level.", 3),
    TrophySpec(2, 4, "G", "Reinkaroshi", "Restart 50 times.", 4),
    TrophySpec(3, 5, "B", "Hammer Time", "Get hit by a hammer.", 5),
    TrophySpec(4, 6, "B", "Pop Idle", "Stick on a pair of headphones.", 6),
    TrophySpec(5, 7, "S", "Unlock Karoshi Ware", "Collect 10 coins in Story Mode.", 7),
    TrophySpec(6, 8, "S", "You are almost rich now", "Collect 15 coins in Story Mode.", 8),
    TrophySpec(7, 9, "G", "You are so rich!", "Collect all 20 coins in Story Mode.", 9),
    TrophySpec(8, 10, "G", "Laser Sunglasses", "Avoid the Boss's lasers in Level 50.", 10),
    TrophySpec(9, 11, "G", "Or Survive Trying", "Complete Level 41.", 11),
    TrophySpec(10, 12, "G", "They lived happily ever after", "Finish Story Mode.", 12),
    TrophySpec(11, 13, "S", "Score 10", "Reach a score of 10 in Karoshi Ware.", 13),
    TrophySpec(12, 14, "G", "Score 50", "Reach a score of 50 in Karoshi Ware.", 14),
    TrophySpec(13, 15, "G", "Score 100", "Reach a score of 100 in Karoshi Ware.", 15),
    TrophySpec(14, 16, "S", "Karoshi One Hundred", "Kill yourself 100 times.", 16),
    TrophySpec(15, 17, "G", "Karoshi One Thousand", "Kill yourself 1000 times.", 17),
    TrophySpec(16, 18, "S", "I'm My Own Boss", "Avoid your boss in Level 18.", 18),
    TrophySpec(17, 19, "S", "I've Got a Crush on You", "Flatten Mrs. Karoshi.", 19),
    TrophySpec(18, 20, "S", "Girl Power", "Take control of Mrs. Karoshi.", 20),
)


@dataclass(frozen=True)
class TrpEntry:
    name: str
    offset: int
    size: int
    flag: int
    data: bytes


@dataclass(frozen=True)
class TrpArchive:
    version: int
    file_size: int
    dev_flag: int
    sha1: bytes
    sha1_ok: bool
    entries: tuple[TrpEntry, ...]

    def get(self, name: str) -> TrpEntry | None:
        return next((e for e in self.entries if e.name == name), None)


# ---------------------------------------------------------------- Self-contained GMS1 game.droid extractor


class GMS1Droid:
    """Minimal read-only parser for Karoshi's GMS1 FORM/IFF assets/game.droid."""

    def __init__(self, data: bytes) -> None:
        if len(data) < 16 or data[:4] != b"FORM":
            raise TrophyError("Invalid game.droid: missing FORM header")
        self.d = data
        self.chunks: dict[str, tuple[int, int]] = {}
        pos = 8
        while pos + 8 <= len(data):
            cname, clen = struct.unpack_from("<4sI", data, pos)
            self.chunks[cname.decode("ascii", errors="replace")] = (pos + 8, clen)
            pos += 8 + clen

        self._pages: dict[int, Image.Image] = {}
        self.sprites: dict[str, int] = {}
        self.backgrounds: dict[str, int] = {}

        if "SPRT" in self.chunks:
            for p in self._ptr_list(self.chunks["SPRT"][0]):
                self.sprites[self._cstr(self._u32(p))] = p

        if "BGND" in self.chunks:
            for p in self._ptr_list(self.chunks["BGND"][0]):
                self.backgrounds[self._cstr(self._u32(p))] = p

    def _u32(self, off: int) -> int:
        return struct.unpack_from("<I", self.d, off)[0]

    def _ptr_list(self, off: int) -> list[int]:
        cnt = self._u32(off)
        return list(struct.unpack_from(f"<{cnt}I", self.d, off + 4))

    def _cstr(self, off: int) -> str:
        end = self.d.index(b"\x00", off)
        return self.d[off:end].decode("utf-8", errors="replace")

    def _extract_png_at(self, blob_off: int) -> bytes:
        if self.d[blob_off : blob_off + 8] != b"\x89PNG\r\n\x1a\n":
            raise TrophyError(f"TXTR blob at 0x{blob_off:x} is not a PNG")
        pos = blob_off + 8
        while pos + 12 <= len(self.d):
            chunk_len = struct.unpack_from(">I", self.d, pos)[0]
            chunk_type = self.d[pos + 4 : pos + 8]
            pos += 12 + chunk_len
            if chunk_type == b"IEND":
                return self.d[blob_off:pos]
        raise TrophyError(f"Truncated PNG in TXTR at 0x{blob_off:x}")

    def page(self, index: int) -> Image.Image:
        if index not in self._pages:
            txtr_off = self.chunks["TXTR"][0]
            ptrs = self._ptr_list(txtr_off)
            if not (0 <= index < len(ptrs)):
                raise TrophyError(f"TXTR page index {index} out of range (0..{len(ptrs) - 1})")
            _scaled, blob_off = struct.unpack_from("<2I", self.d, ptrs[index])
            png_bytes = self._extract_png_at(blob_off)
            with Image.open(io.BytesIO(png_bytes)) as img:
                self._pages[index] = img.convert("RGBA")
        return self._pages[index]

    def _render_tpag(self, tpag_ptr: int, canvas_size: tuple[int, int] | None = None) -> Image.Image:
        sx, sy, sw, sh, tx, ty, tw, th, bw, bh, sheet = struct.unpack_from("<11H", self.d, tpag_ptr)
        w, h = canvas_size if canvas_size is not None else (bw, bh)
        canvas = Image.new("RGBA", (w, h), (0, 0, 0, 0))
        if sw > 0 and sh > 0:
            part = self.page(sheet).crop((sx, sy, sx + sw, sy + sh))
            if (tw, th) != (sw, sh) and tw > 0 and th > 0:
                part = part.resize((tw, th), Image.Resampling.NEAREST)
            canvas.paste(part, (tx, ty))
        return canvas

    def sprite_frames(self, name: str) -> list[Image.Image]:
        if name not in self.sprites:
            raise TrophyError(f"Sprite {name!r} not found in game.droid")
        p = self.sprites[name]
        w, h = self._u32(p + 4), self._u32(p + 8)
        tcnt = self._u32(p + 56)
        tptrs = struct.unpack_from(f"<{tcnt}I", self.d, p + 60)
        return [self._render_tpag(tp, (w, h)) for tp in tptrs]

    def background(self, name: str) -> Image.Image:
        if name not in self.backgrounds:
            raise TrophyError(f"Background {name!r} not found in game.droid")
        p = self.backgrounds[name]
        tptr = self._u32(p + 16)
        return self._render_tpag(tptr)


def read_apk_member(zf: zipfile.ZipFile, *candidates: str) -> bytes:
    names = set(zf.namelist())
    for cand in candidates:
        if cand in names:
            return zf.read(cand)
    raise TrophyError(f"None of {candidates} found in APK")


def open_apk_image(zf: zipfile.ZipFile, *candidates: str) -> Image.Image:
    raw = read_apk_member(zf, *candidates)
    with Image.open(io.BytesIO(raw)) as img:
        return img.convert("RGBA")


# ---------------------------------------------------------------- Helpers & validation


def _sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def _write_atomic(path: Path, data: bytes) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    part = path.with_name(f"{path.name}.{os.getpid()}.part")
    part.write_bytes(data)
    os.replace(part, path)


def _write_if_changed(path: Path, data: bytes) -> None:
    if path.is_file() and path.read_bytes() == data:
        return
    _write_atomic(path, data)


def validate_np_comm_id(comm_id: str) -> str:
    if not isinstance(comm_id, str) or not NP_COMM_ID_RE.fullmatch(comm_id):
        raise TrophyError(f"np_comm_id {comm_id!r} must match ^[A-Z0-9]{{9}}_\\d\\d$")
    if any(comm_id.startswith(prefix) for prefix in RETAIL_PREFIXES):
        raise TrophyError(f"refusing retail np_comm_id {comm_id!r}")
    return comm_id


def total_points(trophies: Sequence[TrophySpec] = KAROSHI_TROPHIES) -> int:
    return sum(GRADE_POINTS[t.grade] for t in trophies)


def encode_png(image: Image.Image) -> bytes:
    buf = io.BytesIO()
    image.convert("RGBA").save(buf, format="PNG", optimize=True)
    return buf.getvalue()


# ---------------------------------------------------------------- Art composition


def _vertical_gradient(size: tuple[int, int], top: tuple[int, int, int], bottom: tuple[int, int, int]) -> Image.Image:
    width, height = size
    img = Image.new("RGBA", size)
    draw = ImageDraw.Draw(img)
    denom = max(height - 1, 1)
    for y in range(height):
        t = y / denom
        rgb = tuple(round(top[i] + (bottom[i] - top[i]) * t) for i in range(3))
        draw.line([(0, y), (width - 1, y)], fill=(*rgb, 255))
    return img


def compose_achievement_icon(frame_32: Image.Image, grade: str) -> Image.Image:
    """Upscale a 32x32 sprAchievement_icons frame 6x (nearest-neighbor -> 192x192) inside a 240x240 grade frame."""
    bg_top, bg_bot, outer, inner, accent = _GRADE_PALETTES[grade]
    w, h = TROPHY_ICON_SIZE
    canvas = _vertical_gradient(TROPHY_ICON_SIZE, bg_top, bg_bot)
    draw = ImageDraw.Draw(canvas)

    # Outer dark rim, grade border, inner hairline bezel
    draw.rectangle([0, 0, w - 1, h - 1], outline=(8, 12, 24, 255), width=4)
    draw.rectangle([5, 5, w - 6, h - 6], outline=(*outer, 255), width=4)
    draw.rectangle([13, 13, w - 14, h - 14], outline=(*inner, 255), width=2)

    # Subtle 1px highlight along top & left of grade border
    draw.line([(6, 6), (w - 7, 6)], fill=(*accent, 255), width=1)
    draw.line([(6, 6), (6, h - 7)], fill=(*accent, 255), width=1)

    # Crisp pixel corner rivets
    for cx, cy in ((17, 17), (w - 23, 17), (17, h - 23), (w - 23, h - 23)):
        draw.rectangle([cx, cy, cx + 5, cy + 5], fill=(*outer, 255))
        draw.rectangle([cx + 1, cy + 1, cx + 2, cy + 2], fill=(*accent, 255))

    # Nearest-neighbor 6x upscale (32x32 -> 192x192), centered at (24, 24)
    sprite = frame_32.convert("RGBA")
    scaled = sprite.resize((192, 192), Image.Resampling.NEAREST)
    canvas.alpha_composite(scaled, (24, 24))
    return canvas


def compose_platinum_icon(apk_icon: Image.Image) -> Image.Image:
    """Compose TROP000.PNG (240x240 RGBA) from Karoshi's app icon with a platinum-silver border & crest."""
    w, h = TROPHY_ICON_SIZE
    _, _, outer, inner, accent = _GRADE_PALETTES["P"]
    canvas = Image.new("RGBA", TROPHY_ICON_SIZE, (14, 22, 40, 255))

    art = apk_icon.convert("RGBA").resize((212, 212), Image.Resampling.LANCZOS)
    canvas.alpha_composite(art, (14, 14))

    # Subtle cool platinum edge shading so the metallic frame stands out
    edge_shade = Image.new("RGBA", TROPHY_ICON_SIZE, (0, 0, 0, 0))
    edraw = ImageDraw.Draw(edge_shade)
    for inset, alpha in ((14, 70), (16, 48), (18, 28), (20, 12)):
        edraw.rectangle([inset, inset, w - 1 - inset, h - 1 - inset], outline=(10, 20, 42, alpha), width=2)
    canvas.alpha_composite(edge_shade)

    draw = ImageDraw.Draw(canvas)
    # Multi-layered platinum-silver frame
    draw.rectangle([0, 0, w - 1, h - 1], outline=(16, 26, 44, 255), width=4)
    draw.rectangle([4, 4, w - 5, h - 5], outline=(*outer, 255), width=6)
    draw.line([(5, 5), (w - 6, 5)], fill=(*accent, 255), width=2)
    draw.line([(5, 5), (5, h - 6)], fill=(*accent, 255), width=2)
    draw.rectangle([11, 11, w - 12, h - 12], outline=(*inner, 255), width=3)

    # Corner platinum studs
    for cx, cy in ((16, 16), (w - 24, 16), (16, h - 24), (w - 24, h - 24)):
        draw.rectangle([cx, cy, cx + 7, cy + 7], fill=(*outer, 255), outline=(24, 40, 68, 255))
        draw.rectangle([cx + 2, cy + 2, cx + 4, cy + 4], fill=(*accent, 255))

    # Crisp 4-point platinum sparkle emblem in top-left sky area
    sx, sy = 40, 40
    sparkle = [
        (sx, sy - 16),
        (sx + 4, sy - 4),
        (sx + 16, sy),
        (sx + 4, sy + 4),
        (sx, sy + 16),
        (sx - 4, sy + 4),
        (sx - 16, sy),
        (sx - 4, sy - 4),
    ]
    draw.polygon(sparkle, fill=(*accent, 255), outline=(92, 136, 178, 255))
    return canvas


def compose_wide_banner(bg_normal: Image.Image, wide_logo: Image.Image, target_size: tuple[int, int]) -> Image.Image:
    """Compose a wide banner (ICON0.PNG 320x176 or startup.png 280x158) from wide_logo over matching sky."""
    del bg_normal  # kept in signature for caller symmetry; sky gradient is matched directly to wide_logo
    tw, th = target_size
    logo = wide_logo.convert("RGBA")

    # Scale wide_logo (310x150) to full target width, preserving aspect ratio, flush at bottom
    lw = tw
    lh = round(logo.height * (tw / logo.width))
    logo_resized = logo.resize((lw, lh), Image.Resampling.LANCZOS)
    top_gap = th - lh

    canvas = Image.new("RGBA", (tw, th))
    if top_gap > 0:
        # Sample wide_logo's sky gradient at horizontal center (avoiding corner edge pixels) and
        # continue its exact linear slope seamlessly upward into the top sky band.
        mid_x = lw // 2
        c0 = logo_resized.getpixel((mid_x, 1))[:3]
        c1 = logo_resized.getpixel((mid_x, min(11, lh - 1)))[:3]
        top_rgb = tuple(max(0, min(255, round(c0[i] + (c0[i] - c1[i]) * (top_gap / 10.0)))) for i in range(3))
        sky = _vertical_gradient((tw, top_gap + 1), top_rgb, c0)
        canvas.paste(sky, (0, 0))

    canvas.paste(logo_resized.crop((0, 1, lw, lh)), (0, top_gap + 1))
    return canvas


# ---------------------------------------------------------------- SFM XML + TRP v2 + TSV + Lock


def escape_xml(text: str) -> str:
    text = text.replace("\r\n", "\n").replace("\r", "\n")
    text = text.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;")
    return text.replace("\n", "&#x0a;")


def _pid_of(item: TrophySpec) -> str:
    return "-1" if item.grade == "P" else "000"


def tropconf_xml(trophies: Sequence[TrophySpec] = KAROSHI_TROPHIES) -> str:
    validate_np_comm_id(NP_COMM_ID)
    lines = [
        f'<trophyconf version="1.1" platform="psp2" policy="{POLICY}">',
        f" <npcommid>{NP_COMM_ID}</npcommid>",
        f" <trophyset-version>{VERSION}</trophyset-version>",
        f' <parental-level license-area="default">{PARENTAL_LEVEL}</parental-level>',
    ]
    for item in trophies:
        hidden = "yes" if item.hidden else "no"
        lines.append(f' <trophy id="{item.id:03d}" hidden="{hidden}" ttype="{item.grade}" pid="{_pid_of(item)}"/>')
    lines.append("</trophyconf>\n")
    return UNSIGNED_SIGNATURE + "\n".join(lines)


def trop_xml(trophies: Sequence[TrophySpec] = KAROSHI_TROPHIES) -> str:
    validate_np_comm_id(NP_COMM_ID)
    lines = [
        f'<trophyconf version="1.1" platform="psp2" policy="{POLICY}">',
        f" <npcommid>{NP_COMM_ID}</npcommid>",
        f" <trophyset-version>{VERSION}</trophyset-version>",
        f' <parental-level license-area="default">{PARENTAL_LEVEL}</parental-level>',
        f" <title-name>{escape_xml(TITLE)}</title-name>",
        f" <title-detail>{escape_xml(DETAIL)}</title-detail>",
    ]
    for item in trophies:
        hidden = "yes" if item.hidden else "no"
        lines.append(f' <trophy id="{item.id:03d}" hidden="{hidden}" ttype="{item.grade}" pid="{_pid_of(item)}">')
        lines.append(f"  <name>{escape_xml(item.name)}</name>")
        lines.append(f"  <detail>{escape_xml(item.detail)}</detail>")
        lines.append(" </trophy>")
    lines.append("</trophyconf>\n")
    return UNSIGNED_SIGNATURE + "\n".join(lines)


def trophies_tsv_text(trophies: Sequence[TrophySpec] = KAROSHI_TROPHIES) -> str:
    """Runtime map consumed by karoshi_trophies.c: `<trophy_id>\\t<ach_id>\\t<grade>\\t<name>`."""
    return "\n".join(f"{t.id}\t{t.ach_id}\t{t.grade}\t{t.name}" for t in trophies) + "\n"


def lock_file_text(trophies: Sequence[TrophySpec] = KAROSHI_TROPHIES) -> str:
    conf_sha = _sha256(tropconf_xml(trophies).encode("utf-8"))
    trop_sha = _sha256(trop_xml(trophies).encode("utf-8"))
    tsv_sha = _sha256(trophies_tsv_text(trophies).encode("utf-8"))
    lines = [
        "# PS Vita trophy ID lock for Karoshi (do not renumber shipped IDs).",
        f"# np_comm_id={NP_COMM_ID}",
        f"# policy={POLICY}",
        f"# points={total_points(trophies)}",
        f"# tropconf_sha256={conf_sha}",
        f"# trop_sha256={trop_sha}",
        f"# tsv_sha256={tsv_sha}",
        "# Columns: <trophy_id>\\t<ach_id>\\t<grade>\\t<frame>\\t<name>",
    ]
    for t in trophies:
        frame_str = "-" if t.frame is None else str(t.frame)
        lines.append(f"{t.id}\t{t.ach_id}\t{t.grade}\t{frame_str}\t{t.name}")
    return "\n".join(lines) + "\n"


def verify_against_lock(lock_path: Path, trophies: Sequence[TrophySpec] = KAROSHI_TROPHIES) -> None:
    if not lock_path.is_file():
        raise TrophyError(f"Trophy lock file not found: {lock_path} (run with --update-lock to generate)")
    actual = lock_path.read_text(encoding="utf-8").replace("\r\n", "\n")
    expected = lock_file_text(trophies)
    if actual != expected:
        raise TrophyError(
            f"Trophy set does not match {lock_path}. "
            "Never renumber shipped trophy IDs; pass --update-lock only if updating intentionally."
        )


def pack_trp(entries: Sequence[tuple[str, bytes]], *, dev_flag: int = 0) -> bytes:
    """Pack (name, bytes) entries into an unencrypted PS Vita v2 TROPHY.TRP container."""
    count = len(entries)
    offset = TRP_HEADER_SIZE + count * TRP_ENTRY_SIZE
    table = bytearray()
    payload = bytearray()
    for name, data in entries:
        raw_name = name.encode("ascii")
        if len(raw_name) >= 32:
            raise TrophyError(f"TRP entry name {name!r} exceeds 31 ASCII bytes")
        table += struct.pack(TRP_ENTRY_FMT, raw_name.ljust(32, b"\0"), offset, len(data), 0, bytes(12))
        payload += data
        pad = (-len(data)) % TRP_ALIGN
        payload += bytes(pad)
        offset += len(data) + pad
    total = offset
    zero_header = struct.pack(
        TRP_HEADER_FMT, TRP_MAGIC, TRP_VERSION, total, count, TRP_ENTRY_SIZE, dev_flag, bytes(20), bytes(16)
    )
    sha1 = hashlib.sha1(zero_header + table + payload).digest()
    header = struct.pack(
        TRP_HEADER_FMT, TRP_MAGIC, TRP_VERSION, total, count, TRP_ENTRY_SIZE, dev_flag, sha1, bytes(16)
    )
    return bytes(header + table + payload)


def unpack_trp(data: bytes) -> TrpArchive:
    if len(data) < TRP_HEADER_SIZE:
        raise TrophyError(f"TRP file too short ({len(data)} bytes)")
    magic, version, file_size, count, entry_size, dev_flag, sha1, pad = struct.unpack(
        TRP_HEADER_FMT, data[:TRP_HEADER_SIZE]
    )
    if magic != TRP_MAGIC:
        raise TrophyError(f"Bad TRP magic {magic:#010x}")
    if version != TRP_VERSION:
        raise TrophyError(f"Unsupported TRP version {version}")
    if entry_size != TRP_ENTRY_SIZE:
        raise TrophyError(f"Unsupported TRP entry size {entry_size}")
    if file_size != len(data):
        raise TrophyError(f"TRP header size {file_size} != file size {len(data)}")
    if pad != bytes(16):
        raise TrophyError("TRP header padding bytes are non-zero")
    table_end = TRP_HEADER_SIZE + count * entry_size
    if table_end > len(data):
        raise TrophyError("TRP entry table extends past EOF")
    expected_sha1 = hashlib.sha1(data[:28] + bytes(20) + data[48:]).digest()
    entries: list[TrpEntry] = []
    for i in range(count):
        at = TRP_HEADER_SIZE + i * entry_size
        raw_name, offset, size, flag, epad = struct.unpack(TRP_ENTRY_FMT, data[at : at + entry_size])
        if epad != bytes(12):
            raise TrophyError(f"TRP entry {i} padding bytes are non-zero")
        name = raw_name.split(b"\0", 1)[0].decode("ascii")
        if offset < table_end or offset + size > len(data) or offset % TRP_ALIGN != 0:
            raise TrophyError(f"TRP entry {name!r} has invalid offset/size ({offset:#x}, {size})")
        entries.append(TrpEntry(name=name, offset=offset, size=size, flag=flag, data=data[offset : offset + size]))
    return TrpArchive(
        version=version,
        file_size=file_size,
        dev_flag=dev_flag,
        sha1=sha1,
        sha1_ok=(sha1 == expected_sha1),
        entries=tuple(entries),
    )


def safe_trp_extract_path(dest_dir: Path, entry_name: str) -> Path:
    if not entry_name or "\x00" in entry_name or "/" in entry_name or "\\" in entry_name or ":" in entry_name:
        raise TrophyError(f"Unsafe TRP entry name: {entry_name!r}")
    if entry_name in (".", ".."):
        raise TrophyError(f"Unsafe TRP entry name: {entry_name!r}")
    posix_p = PurePosixPath(entry_name)
    win_p = PureWindowsPath(entry_name)
    if (
        posix_p.is_absolute()
        or win_p.is_absolute()
        or win_p.drive
        or posix_p.name != entry_name
        or win_p.name != entry_name
    ):
        raise TrophyError(f"Unsafe TRP entry name: {entry_name!r}")
    root = dest_dir.resolve()
    target = (root / entry_name).resolve()
    if target.parent != root or target == root:
        raise TrophyError(f"TRP entry escapes extraction directory: {entry_name!r}")
    return target


def extract_trp(archive: TrpArchive, dest_dir: Path) -> list[Path]:
    dest_dir.mkdir(parents=True, exist_ok=True)
    written: list[Path] = []
    for entry in archive.entries:
        target = safe_trp_extract_path(dest_dir, entry.name)
        target.write_bytes(entry.data)
        written.append(target)
    return written


# ---------------------------------------------------------------- Build & Verify


def build_trophies(
    *,
    apk_path: Path,
    out_dir: Path = DEFAULT_OUT_DIR,
    lock_file: Path = DEFAULT_LOCK_FILE,
    update_lock: bool = False,
) -> tuple[Path, Path]:
    if not apk_path.is_file():
        raise TrophyError(f"APK not found: {apk_path}")

    pts = total_points(KAROSHI_TROPHIES)
    low, high = POLICY_POINTS[POLICY]
    if not (low <= pts <= high):
        raise TrophyError(f"Total points {pts} outside Sony {POLICY!r} budget ({low}-{high})")

    with zipfile.ZipFile(apk_path, "r") as zf:
        droid = GMS1Droid(read_apk_member(zf, "assets/game.droid"))
        ach_frames = droid.sprite_frames("sprAchievement_icons")
        bg_normal = droid.background("bg_normal")
        wide_logo = open_apk_image(zf, "assets/wide_logo.png")
        apk_icon = open_apk_image(zf, "res/drawable-xhdpi/icon.png", "res/drawable/icon.png", "assets/main_logo2.png")

    icon0_bytes = encode_png(compose_wide_banner(bg_normal, wide_logo, ICON0_SIZE))
    entries: list[tuple[str, bytes]] = [
        ("TROPCONF.SFM", tropconf_xml(KAROSHI_TROPHIES).encode("utf-8")),
        ("TROP.SFM", trop_xml(KAROSHI_TROPHIES).encode("utf-8")),
        ("ICON0.PNG", icon0_bytes),
    ]

    for item in KAROSHI_TROPHIES:
        if item.grade == "P":
            img = compose_platinum_icon(apk_icon)
        else:
            assert item.frame is not None
            if not (0 <= item.frame < len(ach_frames)):
                raise TrophyError(f"sprAchievement_icons frame {item.frame} out of range (0..{len(ach_frames) - 1})")
            img = compose_achievement_icon(ach_frames[item.frame], item.grade)
        entries.append((f"TROP{item.id:03d}.PNG", encode_png(img)))

    trp_bytes = pack_trp(entries)
    tsv_bytes = trophies_tsv_text(KAROSHI_TROPHIES).encode("utf-8")

    if update_lock:
        _write_if_changed(lock_file, lock_file_text(KAROSHI_TROPHIES).encode("utf-8"))
    else:
        verify_against_lock(lock_file, KAROSHI_TROPHIES)

    trp_path = out_dir / "TROPHY.TRP"
    tsv_path = out_dir / "trophies.tsv"
    _write_if_changed(trp_path, trp_bytes)
    _write_if_changed(tsv_path, tsv_bytes)

    print(
        f"Trophies: {trp_path} ({len(trp_bytes):,} bytes, {NP_COMM_ID}, "
        f"{len(KAROSHI_TROPHIES)} trophies, {pts} pts)"
    )
    print(f"Trophies TSV: {tsv_path} ({len(KAROSHI_TROPHIES)} entries)")
    return trp_path, tsv_path


def find_pubcmd() -> Path | None:
    if env_path := os.environ.get("PSP2PUBCMD"):
        p = Path(env_path)
        if p.is_file():
            return p
    if found := shutil.which("psp2pubcmd"):
        return Path(found)
    return next((c for c in _PUBCMD_CANDIDATES if c.is_file()), None)


def verify_trp(trp_path: Path, *, use_pubcmd: bool = True) -> tuple[list[str], str]:
    """Validate TROPHY.TRP structure, SHA-1, SFM XML, point budget, PNG dimensions, and optional psp2pubcmd."""
    errors: list[str] = []
    pubcmd_log = ""
    archive = unpack_trp(trp_path.read_bytes())
    if not archive.sha1_ok:
        errors.append("TRP header SHA-1 mismatch")
    conf_entry = archive.get("TROPCONF.SFM")
    trop_entry = archive.get("TROP.SFM")
    icon0_entry = archive.get("ICON0.PNG")
    if conf_entry is None:
        errors.append("missing TROPCONF.SFM")
    if trop_entry is None:
        errors.append("missing TROP.SFM")
    if icon0_entry is None:
        errors.append("missing ICON0.PNG")
    if errors:
        return errors, pubcmd_log

    assert conf_entry and trop_entry and icon0_entry
    with Image.open(io.BytesIO(icon0_entry.data)) as img:
        if img.size != ICON0_SIZE:
            errors.append(f"ICON0.PNG has size {img.size}, expected {ICON0_SIZE}")
        if img.mode != "RGBA":
            errors.append(f"ICON0.PNG has mode {img.mode}, expected RGBA")

    conf_root = ET.fromstring(conf_entry.data.decode("utf-8"))
    trop_root = ET.fromstring(trop_entry.data.decode("utf-8"))
    comm_id = (conf_root.findtext("npcommid") or "").strip()
    try:
        validate_np_comm_id(comm_id)
    except TrophyError as exc:
        errors.append(str(exc))

    conf_trophies = conf_root.findall("trophy")
    trop_trophies = trop_root.findall("trophy")
    if len(conf_trophies) != len(trop_trophies):
        errors.append(f"TROPCONF trophy count ({len(conf_trophies)}) != TROP count ({len(trop_trophies)})")

    pts = 0
    for idx, node in enumerate(conf_trophies):
        tid = int(node.attrib["id"])
        if tid != idx:
            errors.append(f"non-contiguous trophy id {tid} at index {idx}")
        grade = node.attrib["ttype"]
        pts += GRADE_POINTS.get(grade, 0)
        png = archive.get(f"TROP{tid:03d}.PNG")
        if png is None:
            errors.append(f"missing TROP{tid:03d}.PNG")
        else:
            with Image.open(io.BytesIO(png.data)) as img:
                if img.size != TROPHY_ICON_SIZE:
                    errors.append(f"TROP{tid:03d}.PNG has size {img.size}, expected {TROPHY_ICON_SIZE}")
                if img.mode != "RGBA":
                    errors.append(f"TROP{tid:03d}.PNG has mode {img.mode}, expected RGBA")

    for node in trop_trophies:
        name_bytes = len((node.findtext("name") or "").encode("utf-8"))
        detail_bytes = len((node.findtext("detail") or "").encode("utf-8"))
        if name_bytes > MAX_NAME_BYTES:
            errors.append(f"trophy {node.attrib['id']} name exceeds {MAX_NAME_BYTES} UTF-8 bytes ({name_bytes})")
        if detail_bytes > MAX_DETAIL_BYTES:
            errors.append(f"trophy {node.attrib['id']} detail exceeds {MAX_DETAIL_BYTES} UTF-8 bytes ({detail_bytes})")

    policy = conf_root.attrib.get("policy", POLICY)
    low, high = POLICY_POINTS.get(policy, (0, 9999))
    if not (low <= pts <= high):
        errors.append(f"total points {pts} outside Sony {policy!r} budget ({low}-{high})")

    if use_pubcmd:
        pubcmd = find_pubcmd()
        if pubcmd is not None:
            proc = subprocess.run(
                [str(pubcmd), "file_verify", "--iformat", "psp2_trp", str(trp_path)],
                capture_output=True,
                text=True,
                check=False,
            )
            combined = ((proc.stdout or "") + "\n" + (proc.stderr or "")).strip()
            pubcmd_log = combined
            pub_errors = [line.strip() for line in combined.splitlines() if line.lstrip().startswith("[Error]")]
            unexpected = [line for line in pub_errors if "Not signed." not in line]
            if unexpected:
                errors.extend(f"psp2pubcmd: {line}" for line in unexpected)
            elif proc.returncode != 0 and not pub_errors:
                errors.append(f"psp2pubcmd failed ({proc.returncode}): {combined}")

    return errors, pubcmd_log


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Build and verify the Karoshi PS Vita trophy pack (TROPHY.TRP).")
    sub = parser.add_subparsers(dest="cmd", required=True)

    p_build = sub.add_parser("build", help="Build TROPHY.TRP and trophies.tsv from Karoshi APK")
    p_build.add_argument("--apk", type=Path, required=True, help="Path to Karoshi Android APK (v1.2.9)")
    p_build.add_argument("--out", type=Path, default=DEFAULT_OUT_DIR, help="Output directory (default: build/trophies)")
    p_build.add_argument("--lock", type=Path, default=DEFAULT_LOCK_FILE, help="Path to trophies.lock")
    p_build.add_argument("--update-lock", action="store_true", help="Write/update trophies.lock instead of verifying")

    p_verify = sub.add_parser("verify", help="Verify TROPHY.TRP (and run psp2pubcmd when installed)")
    p_verify.add_argument("--trp", dest="trp_opt", type=Path, default=None, help="Path to TROPHY.TRP")
    p_verify.add_argument("trp_pos", nargs="?", type=Path, default=None, help="Optional positional path to TROPHY.TRP")
    p_verify.add_argument("--no-pubcmd", action="store_true", help="Skip Sony psp2pubcmd.exe verification")

    p_dump = sub.add_parser("dump", help="Inspect or extract a TROPHY.TRP archive")
    p_dump.add_argument("trp", type=Path)
    p_dump.add_argument("--extract", type=Path, default=None)

    args = parser.parse_args(argv)
    try:
        if args.cmd == "build":
            build_trophies(
                apk_path=args.apk,
                out_dir=args.out,
                lock_file=args.lock,
                update_lock=args.update_lock,
            )
            return 0
        if args.cmd == "verify":
            trp_path = args.trp_opt or args.trp_pos or (DEFAULT_OUT_DIR / "TROPHY.TRP")
            errs, pub_log = verify_trp(trp_path, use_pubcmd=not args.no_pubcmd)
            if pub_log:
                print(pub_log)
            if errs:
                for err in errs:
                    print(f"ERROR: {err}", file=sys.stderr)
                return 1
            pub = find_pubcmd()
            note = f" (including {pub.name})" if (not args.no_pubcmd and pub) else ""
            print(f"OK: {trp_path}{note}")
            return 0
        if args.cmd == "dump":
            archive = unpack_trp(args.trp.read_bytes())
            print(
                f"TRP v{archive.version}: {archive.file_size:,} bytes, "
                f"{len(archive.entries)} entries, sha1_ok={archive.sha1_ok}"
            )
            for entry in archive.entries:
                print(f"  {entry.name:20s} offset=0x{entry.offset:06x} size={entry.size:7d}")
            if args.extract:
                extract_trp(archive, args.extract)
            return 0
    except (TrophyError, OSError, zipfile.BadZipFile) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
