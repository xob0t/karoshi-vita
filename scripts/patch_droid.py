#!/usr/bin/env python3
"""GMS1 FORM/IFF bytecode v10 binary patcher for Karoshi (Android v1.2.9) -> PS Vita.

Applies minimal, length-preserving, pointer-safe binary patches to `assets/game.droid`:
  1. Main menu (`objMenu_Create_0` + `objM_more_Alarm_0`): switches to the official
     symmetrical 5-button layout (Story, Options, Achievements, Credits, centered
     Karoshi Ware), removing `objM_more` ("More Games" Play Store URL) and
     neutralizing its `url_open` call.
  2. Main menu D-pad navigation (`objMenuBox_Step_0`): replaces the broken legacy
     transition table with full bidirectional 2+2+1 D-pad navigation across all 5
     active buttons (with Karoshi Ware gated on `global.total_coins >= 10`).
  3. On-screen touch button removal (`objButton_jump_Step_0`): keeps `objButton_jump`
     invisible (`visible = 0`) at all times in gamepad mode (`DeviceIsKeypadOpen() == 1`),
     including cutscenes, post-death, and ending screens, while preserving instant
     single-tap Cross (`vk_space`) advance on "next" screens (`image_index >= 3`).
  4. Prompt text (`STRG` in-place): replaces mobile/PC phrasing
     `"Paused#Tap to Resume"` -> `"Paused#Press Button"` and
     `"press any key to skip loading"` -> `"press any button to skip"`.
  5. Karoshi Ware `"don't move!"` jump bug (`objKware_time_Step_0`): changes
     `keyboard_check(ord('X'))` to `keyboard_check(ord(' '))` (32 == `vk_space`)
     so jumping properly registers as movement.
  6. Achievement #4 (`Reinkaroshi`) hardening (`objButton_restart_Step_0`): changes
     `brap == 50` to `brap >= 50` at both restart sites.

All patches preserve the exact byte length of every chunk and every `CODE` entry,
keeping all external chunk/asset pointers untouched while cleanly relinking any
modified `VARI`/`FUNC` occurrence chains.
"""

from __future__ import annotations

import argparse
import struct
import sys
from pathlib import Path
from typing import Any

# GMS1 bytecode v10 opcodes and type encodings
OP_CONV = 0x03
OP_CMP_EQ = 0x13
OP_CMP_NE = 0x14
OP_CMP_GE = 0x15
OP_POP = 0x41
OP_DUP = 0x82
OP_RET = 0x9D
OP_EXIT = 0x9E
OP_POPZ = 0x9F
OP_B = 0xB7
OP_BT = 0xB8
OP_BF = 0xB9
OP_PUSHENV = 0xBB
OP_POPENV = 0xBC
OP_PUSH = 0xC0
OP_CALL = 0xDA
OP_BREAK = 0xFF

TYPE_DOUBLE = 0x0
TYPE_FLOAT = 0x1
TYPE_INT32 = 0x2
TYPE_INT64 = 0x3
TYPE_BOOL = 0x4
TYPE_VAR = 0x5
TYPE_STRING = 0x6
TYPE_INT16 = 0xF

INST_GLOBAL = -5
INST_BUILTIN = -6
INST_LOCAL = -7

REFTYPE_NORMAL = 0xA0

SINGLE_WORD_OPS: dict[int, str] = {
    0x03: "conv",
    0x04: "mul",
    0x05: "div",
    0x06: "rem",
    0x07: "mod",
    0x08: "add",
    0x09: "sub",
    0x0A: "and",
    0x0B: "or",
    0x0C: "xor",
    0x0D: "neg",
    0x0E: "not",
    0x0F: "shl",
    0x10: "shr",
    0x11: "cmp_LT",
    0x12: "cmp_LE",
    0x13: "cmp_EQ",
    0x14: "cmp_NE",
    0x15: "cmp_GE",
    0x16: "cmp_GT",
    0x82: "dup",
    0x9D: "ret",
    0x9E: "exit",
    0x9F: "popz",
}

BRANCH_OPS: dict[int, str] = {
    0xB7: "b",
    0xB8: "bt",
    0xB9: "bf",
    0xBB: "pushenv",
    0xBC: "popenv",
}

TYPE_CHARS: dict[int, str] = {
    0x0: "d",
    0x1: "f",
    0x2: "i",
    0x3: "l",
    0x4: "b",
    0x5: "v",
    0x6: "s",
    0x7: "I",
    0x8: "D",
    0x9: "U",
    0xA: "P",
    0xF: "e",
}

INST_NAMES: dict[int, str] = {
    -1: "self",
    -2: "other",
    -3: "all",
    -4: "noone",
    -5: "global",
    -6: "builtin",
    -7: "local",
}

EXPECTED_CHUNKS = [
    "GEN8", "OPTN", "EXTN", "SOND", "SPRT", "BGND", "PATH", "SCPT",
    "FONT", "TMLN", "OBJT", "ROOM", "DAFL", "TPAG", "CODE", "VARI",
    "FUNC", "STRG", "TXTR", "AUDO",
]


def _sign_extend_24(val: int) -> int:
    return val - 0x1000000 if (val & 0x800000) else val


def _enc_push_e(imm16: int) -> bytes:
    return struct.pack("<I", (OP_PUSH << 24) | (TYPE_INT16 << 16) | (imm16 & 0xFFFF))


def _enc_push_v(inst_i16: int) -> bytes:
    return struct.pack("<II", (OP_PUSH << 24) | (TYPE_VAR << 16) | (inst_i16 & 0xFFFF), 0)


def _enc_pop_v_i(inst_i16: int) -> bytes:
    return struct.pack(
        "<II",
        (OP_POP << 24) | (TYPE_INT32 << 20) | (TYPE_VAR << 16) | (inst_i16 & 0xFFFF),
        0,
    )


def _enc_call_i(argc: int) -> bytes:
    return struct.pack("<II", (OP_CALL << 24) | (TYPE_INT32 << 16) | (argc & 0xFFFF), 0)


def _enc_conv(src_type: int, dst_type: int) -> bytes:
    return struct.pack("<I", (OP_CONV << 24) | (dst_type << 20) | (src_type << 16))


def _enc_cmp(op: int, rhs_type: int, lhs_type: int) -> bytes:
    return struct.pack("<I", (op << 24) | (lhs_type << 20) | (rhs_type << 16))


def _enc_branch(op: int, cur_rel: int, target_rel: int) -> bytes:
    delta_bytes = target_rel - cur_rel
    if delta_bytes % 4 != 0:
        raise ValueError(f"Unaligned branch delta: {cur_rel:#x} -> {target_rel:#x}")
    delta_words = delta_bytes // 4
    if not (-0x800000 <= delta_words <= 0x7FFFFF):
        raise ValueError(f"Branch target out of 24-bit signed range: {delta_words}")
    return struct.pack("<I", (op << 24) | (delta_words & 0x00FFFFFF))


def _enc_exit() -> bytes:
    return struct.pack("<I", (OP_EXIT << 24) | (TYPE_INT32 << 16))


class DroidBuffer:
    """Mutable parser/patcher for a GMS1 FORM/IFF bytecode v10 `game.droid`."""

    def __init__(self, data: bytes | bytearray) -> None:
        self.buf = bytearray(data)
        self.chunks: dict[str, tuple[int, int]] = {}
        self.chunk_order: list[str] = []
        self._parse_form()
        self._parse_strg()
        self._parse_code()
        self._parse_vari()
        self._parse_func()

    def _u32(self, off: int) -> int:
        return struct.unpack_from("<I", self.buf, off)[0]

    def _set_u32(self, off: int, val: int) -> None:
        struct.pack_into("<I", self.buf, off, val)

    def _read_str_at(self, ptr: int) -> str:
        if ptr == 0 or ptr >= len(self.buf):
            raise ValueError(f"Invalid string pointer {ptr:#x}")
        slen = self._u32(ptr - 4)
        if ptr + slen > len(self.buf):
            raise ValueError(f"String length {slen} at {ptr:#x} exceeds file size")
        return self.buf[ptr : ptr + slen].decode("utf-8", errors="strict")

    def _parse_form(self) -> None:
        if len(self.buf) < 8 or self.buf[:4] != b"FORM":
            raise ValueError("Not a GMS1 FORM container (missing FORM magic)")
        form_len = self._u32(4)
        if form_len + 8 != len(self.buf):
            raise ValueError(
                f"FORM size mismatch: header={form_len + 8}, actual={len(self.buf)}"
            )
        pos = 8
        while pos < len(self.buf):
            if pos + 8 > len(self.buf):
                raise ValueError(f"Truncated chunk header at {pos:#x}")
            raw_name, clen = struct.unpack_from("<4sI", self.buf, pos)
            name = raw_name.decode("ascii")
            data_off = pos + 8
            if data_off + clen > len(self.buf):
                raise ValueError(f"Chunk {name} exceeds FORM bounds")
            self.chunks[name] = (data_off, clen)
            self.chunk_order.append(name)
            pos = data_off + clen
        if pos != len(self.buf):
            raise ValueError(f"Trailing bytes after chunks: pos={pos}, len={len(self.buf)}")

        gen8_off, _ = self.chunks["GEN8"]
        bc_ver = self.buf[gen8_off + 1]
        if bc_ver != 10:
            raise ValueError(f"Expected GEN8 bytecode version 10, got {bc_ver}")

    def _parse_strg(self) -> None:
        off, _ = self.chunks["STRG"]
        cnt = self._u32(off)
        self.strg_ptrs = list(struct.unpack_from(f"<{cnt}I", self.buf, off + 4))
        self.strings: list[str] = []
        self.str_ptr_to_idx: dict[int, int] = {}
        for idx, p in enumerate(self.strg_ptrs):
            slen = self._u32(p)
            s = self.buf[p + 4 : p + 4 + slen].decode("utf-8", errors="replace")
            self.strings.append(s)
            self.str_ptr_to_idx[p + 4] = idx

    def _parse_code(self) -> None:
        off, _ = self.chunks["CODE"]
        cnt = self._u32(off)
        ptrs = list(struct.unpack_from(f"<{cnt}I", self.buf, off + 4))
        self.codes: list[dict[str, Any]] = []
        self.code_by_name: dict[str, dict[str, Any]] = {}
        for idx, p in enumerate(ptrs):
            nptr, clen = struct.unpack_from("<II", self.buf, p)
            name = self._read_str_at(nptr)
            entry = {"index": idx, "name": name, "header": p, "offset": p + 8, "length": clen}
            self.codes.append(entry)
            self.code_by_name[name] = entry

    def _parse_vari(self) -> None:
        off, ln = self.chunks["VARI"]
        if ln % 12 != 0:
            raise ValueError(f"VARI chunk size {ln} is not a multiple of 12")
        self.vari_entries: dict[str, dict[str, Any]] = {}
        for idx in range(ln // 12):
            e_off = off + idx * 12
            nptr, occ, first = struct.unpack_from("<III", self.buf, e_off)
            name = self._read_str_at(nptr)
            sidx = self.str_ptr_to_idx[nptr]
            self.vari_entries[name] = {
                "index": idx,
                "entry_off": e_off,
                "name": name,
                "strg_idx": sidx,
                "occ": occ,
                "first": first,
            }

    def _parse_func(self) -> None:
        off, ln = self.chunks["FUNC"]
        if ln % 12 != 0:
            raise ValueError(f"FUNC chunk size {ln} is not a multiple of 12")
        self.func_entries: dict[str, dict[str, Any]] = {}
        for idx in range(ln // 12):
            e_off = off + idx * 12
            nptr, occ, first = struct.unpack_from("<III", self.buf, e_off)
            name = self._read_str_at(nptr)
            sidx = self.str_ptr_to_idx[nptr]
            self.func_entries[name] = {
                "index": idx,
                "entry_off": e_off,
                "name": name,
                "strg_idx": sidx,
                "occ": occ,
                "first": first,
            }

    def find_string_index(self, exact: str) -> int:
        matches = [i for i, s in enumerate(self.strings) if s == exact]
        if len(matches) != 1:
            raise ValueError(f"Expected 1 STRG match for {exact!r}, found {len(matches)}")
        return matches[0]

    def patch_string_inplace(self, old_text: str, new_text: str) -> int:
        sidx = self.find_string_index(old_text)
        p = self.strg_ptrs[sidx]
        old_len = self._u32(p)
        old_bytes = bytes(self.buf[p + 4 : p + 4 + old_len])
        if old_bytes != old_text.encode("utf-8"):
            raise ValueError(f"STRG[{sidx}] bytes mismatch for {old_text!r}")
        new_bytes = new_text.encode("utf-8")
        if len(new_bytes) > old_len:
            raise ValueError(
                f"In-place string patch too long ({len(new_bytes)} > {old_len}): {new_text!r}"
            )
        self._set_u32(p, len(new_bytes))
        self.buf[p + 4 : p + 4 + len(new_bytes)] = new_bytes
        # Zero-fill remaining bytes through original NUL terminator
        pad_start = p + 4 + len(new_bytes)
        pad_end = p + 4 + old_len + 1
        self.buf[pad_start:pad_end] = b"\x00" * (pad_end - pad_start)
        self.strings[sidx] = new_text
        return sidx

    def _walk_chain(self, entry: dict[str, Any]) -> list[tuple[int, int]]:
        occ = entry["occ"]
        addr = entry["first"]
        sidx = entry["strg_idx"]
        nodes: list[tuple[int, int]] = []
        for k in range(occ):
            val = self._u32(addr + 4)
            delta = val & 0x07FFFFFF
            reftype = (val >> 24) & 0xF8
            nodes.append((addr, reftype))
            if k == occ - 1:
                if delta != sidx:
                    raise ValueError(
                        f"Chain {entry['name']} terminal delta {delta} != STRG index {sidx}"
                    )
            else:
                if delta == 0:
                    raise ValueError(f"Chain {entry['name']} has zero delta at {addr:#x}")
                addr += delta
        return nodes

    def _write_chain(self, entry: dict[str, Any], nodes: list[tuple[int, int]]) -> None:
        if not nodes:
            raise ValueError(f"Refusing to empty chain for {entry['name']!r}")
        nodes_sorted = sorted(nodes, key=lambda x: x[0])
        for k in range(len(nodes_sorted) - 1):
            if nodes_sorted[k + 1][0] <= nodes_sorted[k][0]:
                raise ValueError(
                    f"Duplicate or unsorted address in chain {entry['name']!r}"
                )
        sidx = entry["strg_idx"]
        for k, (addr, reftype) in enumerate(nodes_sorted):
            if k < len(nodes_sorted) - 1:
                delta = nodes_sorted[k + 1][0] - addr
                if delta > 0x07FFFFFF:
                    raise ValueError(f"Chain delta overflow ({delta:#x}) for {entry['name']!r}")
            else:
                delta = sidx
            self._set_u32(addr + 4, ((reftype & 0xF8) << 24) | delta)
        e_off = entry["entry_off"]
        self._set_u32(e_off + 4, len(nodes_sorted))
        self._set_u32(e_off + 8, nodes_sorted[0][0])
        entry["occ"] = len(nodes_sorted)
        entry["first"] = nodes_sorted[0][0]

    def relink_var_in_range(
        self,
        var_name: str,
        range_start: int,
        range_end: int,
        new_nodes: list[tuple[int, int]],
    ) -> None:
        entry = self.vari_entries[var_name]
        existing = self._walk_chain(entry)
        kept = [n for n in existing if not (range_start <= n[0] < range_end)]
        self._write_chain(entry, kept + list(new_nodes))

    def relink_func_in_range(
        self,
        func_name: str,
        range_start: int,
        range_end: int,
        new_addrs: list[int],
    ) -> None:
        entry = self.func_entries[func_name]
        existing = self._walk_chain(entry)
        kept = [n for n in existing if not (range_start <= n[0] < range_end)]
        self._write_chain(entry, kept + [(a, 0) for a in new_addrs])

    def _expect_word(self, code: dict[str, Any], rel: int, expected: int) -> None:
        actual = self._u32(code["offset"] + rel)
        if actual != expected:
            raise ValueError(
                f"{code['name']}+0x{rel:04x}: expected 0x{expected:08x}, got 0x{actual:08x}"
            )

    def _patch_word(self, code: dict[str, Any], rel: int, expected: int, replacement: int) -> None:
        self._expect_word(code, rel, expected)
        self._set_u32(code["offset"] + rel, replacement)

    # ------------------------------------------------------------------
    # Patch 1: Hide objM_more & use centered 5-button Main Menu layout
    # ------------------------------------------------------------------
    def apply_patch_main_menu_layout(self) -> None:
        menu_create = self.code_by_name["gml_Object_objMenu_Create_0"]
        # Flip `os_type != 5` (cmp_NE.i.v) -> `os_type == 5` (cmp_EQ.i.v) so Android
        # (os_type == 4) always takes the no-"More Games" layout branch at 0x0178.
        self._patch_word(menu_create, 0x004C, 0x14520000, 0x13520000)
        # Flip `string(os_get_config()) == 'winP8'` (cmp_EQ.s.v) -> `!= 'winP8'` (cmp_NE.s.v)
        # so the centered 5-button layout is selected:
        #   (60, 90)  objM_story (122)    (260, 90)  objM_opt  (125)
        #   (60, 140) objM_ach   (124)    (260, 140) objM_cred (126)
        #                 (160, 210) objM_ware (123)
        self._patch_word(menu_create, 0x022C, 0x13560000, 0x14560000)

        # Defense-in-depth: neutralize `url_open` in `objM_more_Alarm_0` by flipping
        # `os_get_config() != 'PNL'` -> `== 'PNL'`.
        more_alarm = self.code_by_name["gml_Object_objM_more_Alarm_0"]
        self._patch_word(more_alarm, 0x002C, 0x14560000, 0x13560000)

    # ------------------------------------------------------------------
    # Patch 2: Fix Main Menu D-pad navigation for the 5-button layout
    # ------------------------------------------------------------------
    def apply_patch_menu_box_navigation(self) -> None:
        code = self.code_by_name["gml_Object_objMenuBox_Step_0"]
        if code["length"] != 0x04A0:
            raise ValueError(
                f"Unexpected length for {code['name']}: {code['length']} != 1184"
            )
        # Sanity-check start of transition table at 0x013c
        self._expect_word(code, 0x013C, 0xC005FFFA)  # push.v builtin.Target
        self._expect_word(code, 0x0144, 0xC00F007A)  # push.e 122 (objM_story)
        self._expect_word(code, 0x0148, 0x13520000)  # cmp_EQ.i.v

        base = code["offset"]
        table_start_rel = 0x013C
        table_end_rel = 0x04A0

        # Layout:
        #   122 (Story, 60,90)    <->  125 (Options, 260,90)
        #       ^                           ^
        #       v                           v
        #   124 (Ach, 60,140)     <->  126 (Credits, 260,140)
        #       ^                           ^
        #       v (coins >= 10)             v (coins >= 10)
        #            123 (Karoshi Ware, 160,210)
        #
        # Action spec per direction:
        #   None             -> exit (stay on current button)
        #   ("set", obj_id)  -> Target = obj_id; exit
        #   ("ware", 123)    -> if (global.total_coins >= 10) Target = 123; exit
        transitions: list[tuple[int, dict[str, Any]]] = [
            (122, {"Up": None, "Down": ("set", 124), "Left": None, "Right": ("set", 125)}),
            (124, {"Up": ("set", 122), "Down": ("ware", 123), "Left": None, "Right": ("set", 126)}),
            (126, {"Up": ("set", 125), "Down": ("ware", 123), "Left": ("set", 124), "Right": None}),
            (125, {"Up": None, "Down": ("set", 126), "Left": ("set", 122), "Right": None}),
            (123, {"Up": ("set", 124), "Down": None, "Left": ("set", 124), "Right": ("set", 126)}),
        ]

        out = bytearray()
        var_refs: dict[str, list[tuple[int, int]]] = {
            "Target": [],
            "Up": [],
            "Down": [],
            "Left": [],
            "Right": [],
            "total_coins": [],
        }

        def cur_rel() -> int:
            return table_start_rel + len(out)

        def emit(b: bytes) -> None:
            out.extend(b)

        def emit_var(name: str, inst_bytes: bytes) -> None:
            var_refs[name].append((base + cur_rel(), REFTYPE_NORMAL))
            emit(inst_bytes)

        for target_id, dirs in transitions:
            # Header: if (Target != target_id) goto next_block
            emit_var("Target", _enc_push_v(INST_BUILTIN))
            emit(_enc_push_e(target_id))
            emit(_enc_cmp(OP_CMP_EQ, TYPE_INT32, TYPE_VAR))
            block_bf_pos = len(out)
            emit(b"\x00\x00\x00\x00")  # patched after block ends

            for dname in ("Up", "Down", "Left", "Right"):
                action = dirs[dname]
                emit_var(dname, _enc_push_v(INST_LOCAL))
                emit(_enc_push_e(1))
                emit(_enc_cmp(OP_CMP_EQ, TYPE_INT32, TYPE_VAR))
                dir_bf_pos = len(out)
                emit(b"\x00\x00\x00\x00")

                if action is None:
                    emit(_enc_exit())
                elif action[0] == "set":
                    emit(_enc_push_e(action[1]))
                    emit_var("Target", _enc_pop_v_i(INST_BUILTIN))
                    emit(_enc_exit())
                elif action[0] == "ware":
                    emit_var("total_coins", _enc_push_v(INST_GLOBAL))
                    emit(_enc_push_e(10))
                    emit(_enc_cmp(OP_CMP_GE, TYPE_INT32, TYPE_VAR))
                    coin_bf_pos = len(out)
                    emit(b"\x00\x00\x00\x00")
                    emit(_enc_push_e(action[1]))
                    emit_var("Target", _enc_pop_v_i(INST_BUILTIN))
                    coin_exit_rel = cur_rel()
                    out[coin_bf_pos : coin_bf_pos + 4] = _enc_branch(
                        OP_BF, table_start_rel + coin_bf_pos, coin_exit_rel
                    )
                    emit(_enc_exit())
                else:
                    raise AssertionError(f"Unknown action {action!r}")

                after_dir_rel = cur_rel()
                out[dir_bf_pos : dir_bf_pos + 4] = _enc_branch(
                    OP_BF, table_start_rel + dir_bf_pos, after_dir_rel
                )

            after_block_rel = cur_rel()
            out[block_bf_pos : block_bf_pos + 4] = _enc_branch(
                OP_BF, table_start_rel + block_bf_pos, after_block_rel
            )

        avail = table_end_rel - table_start_rel
        if len(out) > avail or (avail - len(out)) % 4 != 0:
            raise ValueError(
                f"MenuBox table size mismatch: built={len(out)}, available={avail}"
            )
        while len(out) < avail:
            emit(_enc_exit())

        # Relink VARI chains BEFORE overwriting old chain pointers in `self.buf`
        range_start = base + table_start_rel
        range_end = base + table_end_rel
        saved_chains = {
            vname: [
                n
                for n in self._walk_chain(self.vari_entries[vname])
                if not (range_start <= n[0] < range_end)
            ]
            for vname in var_refs
        }

        self.buf[range_start:range_end] = out

        for vname, new_nodes in var_refs.items():
            self._write_chain(self.vari_entries[vname], saved_chains[vname] + new_nodes)

    # ------------------------------------------------------------------
    # Patch 3: Hide residual objButton_jump ("next") in gamepad mode
    # ------------------------------------------------------------------
    def apply_patch_button_jump_visibility(self) -> None:
        code = self.code_by_name["gml_Object_objButton_jump_Step_0"]
        if code["length"] != 0x0280:
            raise ValueError(
                f"Unexpected length for {code['name']}: {code['length']} != 640"
            )
        # Sanity-check prefix 0x0000..0x00c4
        self._expect_word(code, 0x0000, 0xDA020000)  # call.i DeviceIsKeypadOpen(0)
        self._expect_word(code, 0x0014, 0xC00F0003)  # push.e 3
        self._expect_word(code, 0x00B4, 0xC005FFFA)  # push.v builtin.visible
        self._expect_word(code, 0x00C0, 0xB9000070)  # bf -> 0x0280

        base = code["offset"]
        prefix_start_rel = 0x0000
        prefix_end_rel = 0x00C4
        code_end_rel = 0x0280

        # New prefix semantics:
        #   if (DeviceIsKeypadOpen()) {
        #       visible = 0;
        #       if (image_index < 3) goto 0x0280;  // live gameplay: stay inactive
        #       goto 0x00c4;                       // "next" mode: invisible, quick-tap Cross works!
        #   } else {
        #       visible = 1;
        #       goto 0x00c4;
        #   }
        out = bytearray()
        var_refs: dict[str, list[tuple[int, int]]] = {
            "visible": [],
            "image_index": [],
            "MessageSelect": [],
        }
        func_refs: dict[str, list[int]] = {
            "DeviceIsKeypadOpen": [],
            "instance_exists": [],
        }

        def cur_rel() -> int:
            return prefix_start_rel + len(out)

        def emit(b: bytes) -> None:
            out.extend(b)

        # 0x0000: call.i DeviceIsKeypadOpen(argc=0)
        func_refs["DeviceIsKeypadOpen"].append(base + cur_rel())
        emit(_enc_call_i(0))
        emit(_enc_conv(TYPE_VAR, TYPE_BOOL))
        bf_touch_pos = len(out)
        emit(b"\x00\x00\x00\x00")

        # Gamepad branch: visible = 0; if (image_index < 3) goto 0x0280; goto 0x00c4;
        emit(_enc_push_e(0))
        var_refs["visible"].append((base + cur_rel(), REFTYPE_NORMAL))
        emit(_enc_pop_v_i(INST_BUILTIN))
        var_refs["image_index"].append((base + cur_rel(), REFTYPE_NORMAL))
        emit(_enc_push_v(INST_BUILTIN))
        emit(_enc_push_e(3))
        emit(_enc_cmp(OP_CMP_GE, TYPE_INT32, TYPE_VAR))
        emit(_enc_branch(OP_BF, cur_rel(), code_end_rel))
        emit(_enc_branch(OP_B, cur_rel(), prefix_end_rel))

        # Touch branch: visible = 1; goto 0x00c4;
        touch_rel = cur_rel()
        out[bf_touch_pos : bf_touch_pos + 4] = _enc_branch(
            OP_BF, prefix_start_rel + bf_touch_pos, touch_rel
        )
        emit(_enc_push_e(1))
        var_refs["visible"].append((base + cur_rel(), REFTYPE_NORMAL))
        emit(_enc_pop_v_i(INST_BUILTIN))
        emit(_enc_branch(OP_B, cur_rel(), prefix_end_rel))

        avail = prefix_end_rel - prefix_start_rel
        if len(out) > avail or (avail - len(out)) % 4 != 0:
            raise ValueError(
                f"objButton_jump prefix size mismatch: built={len(out)}, available={avail}"
            )
        while len(out) < avail:
            emit(_enc_exit())

        range_start = base + prefix_start_rel
        range_end = base + prefix_end_rel
        saved_var_chains = {
            vname: [
                n
                for n in self._walk_chain(self.vari_entries[vname])
                if not (range_start <= n[0] < range_end)
            ]
            for vname in var_refs
        }
        saved_func_chains = {
            fname: [
                n
                for n in self._walk_chain(self.func_entries[fname])
                if not (range_start <= n[0] < range_end)
            ]
            for fname in func_refs
        }

        self.buf[range_start:range_end] = out

        for vname, new_nodes in var_refs.items():
            self._write_chain(self.vari_entries[vname], saved_var_chains[vname] + new_nodes)
        for fname, new_addrs in func_refs.items():
            self._write_chain(
                self.func_entries[fname],
                saved_func_chains[fname] + [(a, 0) for a in new_addrs],
            )

    # ------------------------------------------------------------------
    # Patch 4: Replace mobile/PC prompt strings in STRG (in-place)
    # ------------------------------------------------------------------
    def apply_patch_prompt_strings(self) -> None:
        self.patch_string_inplace("Paused#Tap to Resume", "Paused#Press Button")
        self.patch_string_inplace(
            "press any key to skip loading", "press any button to skip"
        )

    # ------------------------------------------------------------------
    # Patch 5: Fix objKware_time_Step_0 "don't move!" jump key bug
    # ------------------------------------------------------------------
    def apply_patch_kware_dont_move_jump(self) -> None:
        code = self.code_by_name["gml_Object_objKware_time_Step_0"]
        x_idx = self.find_string_index("X")
        space_idx = self.find_string_index(" ")
        # 0x00d4: push.s 'X' -> push.s ' ' so ord(' ') == 32 (vk_space)
        self._expect_word(code, 0x00D4, 0xC0060000)
        self._patch_word(code, 0x00D8, x_idx, space_idx)

    # ------------------------------------------------------------------
    # Patch 6: Harden Achievement #4 (brap == 50 -> brap >= 50)
    # ------------------------------------------------------------------
    def apply_patch_restart_achievement_check(self) -> None:
        code = self.code_by_name["gml_Object_objButton_restart_Step_0"]
        # Both `if (brap == 50)` checks -> `if (brap >= 50)`
        self._patch_word(code, 0x0200, 0x13520000, 0x15520000)
        self._patch_word(code, 0x04C4, 0x13520000, 0x15520000)


def patch_droid_bytes(data: bytes, *, verify: bool = True) -> bytes:
    """Apply all PS Vita patches to raw `game.droid` bytes and return patched bytes."""
    droid = DroidBuffer(data)
    droid.apply_patch_main_menu_layout()
    droid.apply_patch_menu_box_navigation()
    droid.apply_patch_button_jump_visibility()
    droid.apply_patch_prompt_strings()
    droid.apply_patch_kware_dont_move_jump()
    droid.apply_patch_restart_achievement_check()
    result = bytes(droid.buf)
    if len(result) != len(data):
        raise RuntimeError(
            f"Internal error: patched length {len(result)} != original {len(data)}"
        )
    if verify:
        verify_droid(result)
    return result


def _parse_for_verify(data: bytes) -> dict[str, Any]:
    if len(data) < 8 or data[:4] != b"FORM":
        raise ValueError("Invalid FORM magic")
    form_len = struct.unpack_from("<I", data, 4)[0]
    if form_len + 8 != len(data):
        raise ValueError(f"FORM length mismatch: {form_len + 8} vs {len(data)}")

    pos = 8
    chunks: dict[str, tuple[int, int]] = {}
    order: list[str] = []
    while pos < len(data):
        raw_name, clen = struct.unpack_from("<4sI", data, pos)
        cname = raw_name.decode("ascii")
        if pos + 8 + clen > len(data):
            raise ValueError(f"Chunk {cname} out of bounds")
        chunks[cname] = (pos + 8, clen)
        order.append(cname)
        pos += 8 + clen
    if pos != len(data):
        raise ValueError("Trailing bytes after last chunk")

    def u32(off: int) -> int:
        return struct.unpack_from("<I", data, off)[0]

    def ptr_list(off: int) -> list[int]:
        cnt = u32(off)
        return list(struct.unpack_from(f"<{cnt}I", data, off + 4))

    def read_str_at(ptr: int) -> str:
        slen = u32(ptr - 4)
        if data[ptr + slen] != 0:
            raise ValueError(f"String at {ptr:#x} not NUL-terminated")
        return data[ptr : ptr + slen].decode("utf-8", errors="strict")

    # STRG
    strg_ptrs = ptr_list(chunks["STRG"][0])
    strings: list[str] = []
    str_ptr_to_idx: dict[int, int] = {}
    for idx, p in enumerate(strg_ptrs):
        slen = u32(p)
        if p + 4 + slen >= len(data) or data[p + 4 + slen] != 0:
            raise ValueError(f"STRG[{idx}] at {p:#x} invalid or not NUL-terminated")
        strings.append(data[p + 4 : p + 4 + slen].decode("utf-8", errors="replace"))
        str_ptr_to_idx[p + 4] = idx

    # GEN8
    g_off, _ = chunks["GEN8"]
    bc_ver = data[g_off + 1]
    if bc_ver != 10:
        raise ValueError(f"GEN8 bytecode_version={bc_ver}, expected 10")
    game_name = read_str_at(u32(g_off + 40))

    # OBJT names (for pretty disassembly)
    objt_ptrs = ptr_list(chunks["OBJT"][0])
    obj_names = [read_str_at(u32(p)) for p in objt_ptrs]

    # CODE entries
    code_ptrs = ptr_list(chunks["CODE"][0])
    codes: list[dict[str, Any]] = []
    for idx, p in enumerate(code_ptrs):
        nptr, clen = struct.unpack_from("<II", data, p)
        if clen % 4 != 0 or p + 8 + clen > chunks["CODE"][0] + chunks["CODE"][1]:
            raise ValueError(f"CODE[{idx}] invalid length {clen}")
        codes.append({
            "index": idx,
            "name": read_str_at(nptr),
            "offset": p + 8,
            "length": clen,
        })

    # VARI occurrence chains
    var_refs: dict[int, tuple[str, int]] = {}
    v_off, v_len = chunks["VARI"]
    if v_len % 12 != 0:
        raise ValueError(f"VARI size {v_len} not divisible by 12")
    vari_count = v_len // 12
    for idx in range(vari_count):
        nptr, occ, first = struct.unpack_from("<III", data, v_off + idx * 12)
        vname = read_str_at(nptr)
        sidx = str_ptr_to_idx[nptr]
        if occ == 0:
            raise ValueError(f"VARI[{idx}] {vname!r} has 0 occurrences")
        addr = first
        for k in range(occ):
            if addr in var_refs:
                raise ValueError(f"Duplicate VARI ref address {addr:#x} for {vname!r}")
            val = u32(addr + 4)
            delta = val & 0x07FFFFFF
            reftype = (val >> 24) & 0xF8
            var_refs[addr] = (vname, reftype)
            if k == occ - 1:
                if delta != sidx:
                    raise ValueError(
                        f"VARI[{idx}] {vname!r} last node delta {delta} != STRG[{sidx}]"
                    )
            else:
                if delta == 0:
                    raise ValueError(f"VARI[{idx}] {vname!r} zero delta at {addr:#x}")
                addr += delta

    # FUNC occurrence chains
    func_refs: dict[int, str] = {}
    f_off, f_len = chunks["FUNC"]
    if f_len % 12 != 0:
        raise ValueError(f"FUNC size {f_len} not divisible by 12")
    func_count = f_len // 12
    for idx in range(func_count):
        nptr, occ, first = struct.unpack_from("<III", data, f_off + idx * 12)
        fname = read_str_at(nptr)
        sidx = str_ptr_to_idx[nptr]
        if occ == 0:
            raise ValueError(f"FUNC[{idx}] {fname!r} has 0 occurrences")
        addr = first
        for k in range(occ):
            if addr in func_refs:
                raise ValueError(f"Duplicate FUNC ref address {addr:#x} for {fname!r}")
            val = u32(addr + 4)
            delta = val & 0x07FFFFFF
            func_refs[addr] = fname
            if k == occ - 1:
                if delta != sidx:
                    raise ValueError(
                        f"FUNC[{idx}] {fname!r} last node delta {delta} != STRG[{sidx}]"
                    )
            else:
                if delta == 0:
                    raise ValueError(f"FUNC[{idx}] {fname!r} zero delta at {addr:#x}")
                addr += delta

    # Structural sanity checks on remaining asset chunks
    tpag_ptrs = ptr_list(chunks["TPAG"][0])
    tpag_set = set(tpag_ptrs)

    txtr_ptrs = ptr_list(chunks["TXTR"][0])
    for idx, p in enumerate(txtr_ptrs):
        _, blob_off = struct.unpack_from("<2I", data, p)
        if data[blob_off : blob_off + 8] != b"\x89PNG\r\n\x1a\n":
            raise ValueError(f"TXTR[{idx}] missing PNG header at {blob_off:#x}")
        if data.find(b"IEND", blob_off) == -1:
            raise ValueError(f"TXTR[{idx}] missing PNG IEND")

    audo_ptrs = ptr_list(chunks["AUDO"][0])
    for idx, p in enumerate(audo_ptrs):
        alen = u32(p)
        if p + 4 + alen > chunks["AUDO"][0] + chunks["AUDO"][1]:
            raise ValueError(f"AUDO[{idx}] length {alen} out of bounds")

    sprt_ptrs = ptr_list(chunks["SPRT"][0])
    for idx, p in enumerate(sprt_ptrs):
        nptr = u32(p)
        _ = read_str_at(nptr)
        tcnt = u32(p + 56)
        for tp in struct.unpack_from(f"<{tcnt}I", data, p + 60):
            if tp not in tpag_set:
                raise ValueError(f"SPRT[{idx}] references unknown TPAG {tp:#x}")

    room_ptrs = ptr_list(chunks["ROOM"][0])
    for idx, p in enumerate(room_ptrs):
        _ = read_str_at(u32(p))

    sond_ptrs = ptr_list(chunks["SOND"][0])
    for idx, p in enumerate(sond_ptrs):
        _ = read_str_at(u32(p))

    return {
        "chunks": chunks,
        "chunk_order": order,
        "game_name": game_name,
        "strings": strings,
        "obj_names": obj_names,
        "codes": codes,
        "var_refs": var_refs,
        "func_refs": func_refs,
        "counts": {
            "STRG": len(strings),
            "CODE": len(codes),
            "VARI": vari_count,
            "FUNC": func_count,
            "OBJT": len(objt_ptrs),
            "ROOM": len(room_ptrs),
            "SPRT": len(sprt_ptrs),
            "TPAG": len(tpag_ptrs),
            "TXTR": len(txtr_ptrs),
            "AUDO": len(audo_ptrs),
            "SOND": len(sond_ptrs),
        },
    }


def _disasm_entry(
    data: bytes,
    code: dict[str, Any],
    strings: list[str],
    obj_names: list[str],
    var_refs: dict[int, tuple[str, int]],
    func_refs: dict[int, str],
) -> tuple[list[str], set[int], set[int]]:
    """Disassemble one CODE entry, asserting 0 unknown opcodes and valid branches."""
    start = code["offset"]
    end = start + code["length"]
    cur = start
    lines: list[str] = []
    seen_vars: set[int] = set()
    seen_funcs: set[int] = set()
    inst_offsets: set[int] = set()
    branch_targets: list[tuple[int, int]] = []

    def fmt_inst(inst_i16: int) -> str:
        if inst_i16 in INST_NAMES:
            return INST_NAMES[inst_i16]
        if 0 <= inst_i16 < len(obj_names):
            return f"obj:{obj_names[inst_i16]}"
        return str(inst_i16)

    while cur < end:
        rel = cur - start
        inst_offsets.add(rel)
        w = struct.unpack_from("<I", data, cur)[0]
        op = (w >> 24) & 0xFF
        t1 = (w >> 16) & 0x0F
        t2 = (w >> 20) & 0x0F
        imm16_u = w & 0xFFFF
        imm16_s = imm16_u - 0x10000 if (imm16_u & 0x8000) else imm16_u

        if op in SINGLE_WORD_OPS:
            mnem = SINGLE_WORD_OPS[op]
            if op == 0x82:
                lines.append(f"  {rel:04x}: dup.{TYPE_CHARS[t1]} {imm16_u}")
            elif op in (0x9D, 0x9E, 0x9F, 0x0D, 0x0E):
                lines.append(f"  {rel:04x}: {mnem}.{TYPE_CHARS[t1]}")
            else:
                lines.append(f"  {rel:04x}: {mnem}.{TYPE_CHARS[t1]}.{TYPE_CHARS[t2]}")
            cur += 4
        elif op in BRANCH_OPS:
            mnem = BRANCH_OPS[op]
            raw24 = w & 0x00FFFFFF
            if op == OP_POPENV and raw24 == 0x800000:
                lines.append(f"  {rel:04x}: popenv <drop>")
            else:
                target = rel + _sign_extend_24(raw24) * 4
                branch_targets.append((rel, target))
                lines.append(f"  {rel:04x}: {mnem} -> 0x{target:04x}")
            cur += 4
        elif op == OP_POP:
            if t1 == TYPE_INT16:
                lines.append(f"  {rel:04x}: pop.swap {imm16_u}")
                cur += 4
            else:
                if cur not in var_refs:
                    raise ValueError(
                        f"{code['name']}+0x{rel:04x}: pop.v missing VARI chain ref"
                    )
                seen_vars.add(cur)
                vname, reftype = var_refs[cur]
                vstr = (
                    f"{fmt_inst(imm16_s)}.{vname}"
                    if reftype == REFTYPE_NORMAL
                    else f"[0x{reftype:02x}:{fmt_inst(imm16_s)}].{vname}"
                )
                lines.append(f"  {rel:04x}: pop.{TYPE_CHARS[t1]}.{TYPE_CHARS[t2]} {vstr}")
                cur += 8
        elif op == OP_PUSH:
            if t1 == TYPE_INT16:
                lines.append(f"  {rel:04x}: push.e {imm16_s}")
                cur += 4
            elif t1 == TYPE_DOUBLE:
                val = struct.unpack_from("<d", data, cur + 4)[0]
                lines.append(f"  {rel:04x}: push.d {val}")
                cur += 12
            elif t1 == TYPE_FLOAT:
                val = struct.unpack_from("<f", data, cur + 4)[0]
                lines.append(f"  {rel:04x}: push.f {val}")
                cur += 8
            elif t1 in (TYPE_INT32, TYPE_BOOL):
                val = struct.unpack_from("<i", data, cur + 4)[0]
                lines.append(f"  {rel:04x}: push.{TYPE_CHARS[t1]} {val}")
                cur += 8
            elif t1 == TYPE_INT64:
                val = struct.unpack_from("<q", data, cur + 4)[0]
                lines.append(f"  {rel:04x}: push.l {val}")
                cur += 12
            elif t1 == TYPE_STRING:
                sidx = struct.unpack_from("<I", data, cur + 4)[0]
                if not (0 <= sidx < len(strings)):
                    raise ValueError(
                        f"{code['name']}+0x{rel:04x}: invalid string index {sidx}"
                    )
                lines.append(f"  {rel:04x}: push.s {strings[sidx]!r}")
                cur += 8
            elif t1 == TYPE_VAR:
                if cur not in var_refs:
                    raise ValueError(
                        f"{code['name']}+0x{rel:04x}: push.v missing VARI chain ref"
                    )
                seen_vars.add(cur)
                vname, reftype = var_refs[cur]
                vstr = (
                    f"{fmt_inst(imm16_s)}.{vname}"
                    if reftype == REFTYPE_NORMAL
                    else f"[0x{reftype:02x}:{fmt_inst(imm16_s)}].{vname}"
                )
                lines.append(f"  {rel:04x}: push.v {vstr}")
                cur += 8
            else:
                raise ValueError(
                    f"{code['name']}+0x{rel:04x}: unknown push type 0x{t1:x} (0x{w:08x})"
                )
        elif op == OP_CALL:
            if cur not in func_refs:
                raise ValueError(
                    f"{code['name']}+0x{rel:04x}: call.i missing FUNC chain ref"
                )
            seen_funcs.add(cur)
            fname = func_refs[cur]
            lines.append(f"  {rel:04x}: call.{TYPE_CHARS[t1]} {fname}(argc={imm16_u})")
            cur += 8
        elif op == OP_BREAK:
            lines.append(f"  {rel:04x}: break {imm16_s}")
            cur += 4
        else:
            raise ValueError(
                f"{code['name']}+0x{rel:04x}: unknown opcode 0x{op:02x} (0x{w:08x})"
            )

    if cur != end:
        raise ValueError(f"{code['name']}: instruction stream overran end ({cur} != {end})")

    valid_targets = inst_offsets | {code["length"]}
    for src_rel, dst_rel in branch_targets:
        if dst_rel not in valid_targets:
            raise ValueError(
                f"{code['name']}+0x{src_rel:04x}: branch target 0x{dst_rel:04x} "
                f"is not an instruction boundary"
            )

    return lines, seen_vars, seen_funcs


def verify_droid(data: bytes) -> dict[str, Any]:
    """Perform exhaustive structural, pointer-chain, and disassembly verification."""
    parsed = _parse_for_verify(data)
    if parsed["chunk_order"] != EXPECTED_CHUNKS:
        raise ValueError(
            f"Unexpected chunk order: {parsed['chunk_order']} != {EXPECTED_CHUNKS}"
        )

    all_seen_vars: set[int] = set()
    all_seen_funcs: set[int] = set()
    for code in parsed["codes"]:
        _, sv, sf = _disasm_entry(
            data,
            code,
            parsed["strings"],
            parsed["obj_names"],
            parsed["var_refs"],
            parsed["func_refs"],
        )
        all_seen_vars.update(sv)
        all_seen_funcs.update(sf)

    expected_vars = set(parsed["var_refs"].keys())
    expected_funcs = set(parsed["func_refs"].keys())
    if all_seen_vars != expected_vars:
        extra_vari = expected_vars - all_seen_vars
        missing_vari = all_seen_vars - expected_vars
        raise ValueError(
            f"VARI bijection failed: dangling={len(extra_vari)}, missing={len(missing_vari)}"
        )
    if all_seen_funcs != expected_funcs:
        extra_func = expected_funcs - all_seen_funcs
        missing_func = all_seen_funcs - expected_funcs
        raise ValueError(
            f"FUNC bijection failed: dangling={len(extra_func)}, missing={len(missing_func)}"
        )

    return {
        "size": len(data),
        "game_name": parsed["game_name"],
        "chunks": parsed["chunk_order"],
        "counts": parsed["counts"],
        "total_var_refs": len(all_seen_vars),
        "total_func_refs": len(all_seen_funcs),
    }


def disasm_code_by_name(data: bytes, code_name: str) -> list[str]:
    """Disassemble a single CODE entry by exact name."""
    parsed = _parse_for_verify(data)
    for code in parsed["codes"]:
        if code["name"] == code_name:
            lines, _, _ = _disasm_entry(
                data,
                code,
                parsed["strings"],
                parsed["obj_names"],
                parsed["var_refs"],
                parsed["func_refs"],
            )
            return lines
    raise KeyError(f"CODE entry not found: {code_name!r}")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Patch Karoshi (Android v1.2.9) game.droid for PS Vita."
    )
    parser.add_argument("input", type=Path, help="Path to original game.droid")
    parser.add_argument("output", type=Path, help="Path to write patched game.droid")
    parser.add_argument(
        "--verify",
        action="store_true",
        help="Run full FORM/VARI/FUNC/bytecode disassembly verification on output",
    )
    args = parser.parse_args(argv)

    raw = args.input.read_bytes()
    patched = patch_droid_bytes(raw, verify=args.verify)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(patched)

    if args.verify:
        info = verify_droid(patched)
        print(
            f"Patched & verified {args.output} ({info['size']:,} bytes): "
            f"{info['counts']['CODE']} CODE entries, "
            f"{info['total_var_refs']} VARI refs, "
            f"{info['total_func_refs']} FUNC refs, 0 unknown opcodes."
        )
    else:
        print(f"Patched {args.output} ({len(patched):,} bytes).")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
