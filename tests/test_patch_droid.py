#!/usr/bin/env python3
"""Comprehensive verification and bytecode-execution tests for patch_droid.py and prepare_apk.py."""

from __future__ import annotations

import struct
import sys
import tempfile
import unittest
import zipfile
from collections import deque
from pathlib import Path
from typing import Any, Callable

REPO_ROOT = Path(__file__).resolve().parent.parent
SCRIPTS_DIR = REPO_ROOT / "scripts"
if str(SCRIPTS_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPTS_DIR))

import patch_droid  # noqa: E402
import prepare_apk  # noqa: E402

INPUT_APK = REPO_ROOT / "Karoshi+v1.2.9.apk"


class MiniGMS1VM:
    """Minimal GMS1 bytecode v10 interpreter for verifying patched CODE entries."""

    def __init__(self, data: bytes) -> None:
        self.data = data
        self.parsed = patch_droid._parse_for_verify(data)
        self.code_by_name = {c["name"]: c for c in self.parsed["codes"]}

    def run(
        self,
        code_name: str,
        *,
        builtins: dict[str, Any] | None = None,
        globals_: dict[str, Any] | None = None,
        locals_: dict[str, Any] | None = None,
        funcs: dict[str, Callable[..., Any]] | None = None,
        max_steps: int = 2000,
    ) -> dict[str, Any]:
        code = self.code_by_name[code_name]
        start = code["offset"]
        end = start + code["length"]
        strings = self.parsed["strings"]
        var_refs = self.parsed["var_refs"]
        func_refs = self.parsed["func_refs"]

        env_builtin: dict[str, Any] = dict(builtins or {})
        env_global: dict[str, Any] = dict(globals_ or {})
        env_local: dict[str, Any] = dict(locals_ or {})
        fn_map: dict[str, Callable[..., Any]] = dict(funcs or {})
        calls: list[tuple[str, list[Any]]] = []

        stack: list[Any] = []
        pc = start
        steps = 0

        def get_store(inst_i16: int) -> dict[str, Any]:
            if inst_i16 == -5:
                return env_global
            if inst_i16 == -7:
                return env_local
            return env_builtin

        while pc < end:
            steps += 1
            if steps > max_steps:
                raise RuntimeError(f"VM exceeded {max_steps} steps in {code_name}")
            w = struct.unpack_from("<I", self.data, pc)[0]
            op = (w >> 24) & 0xFF
            t1 = (w >> 16) & 0x0F
            imm16_u = w & 0xFFFF
            imm16_s = imm16_u - 0x10000 if (imm16_u & 0x8000) else imm16_u

            if op == 0xC0:  # push
                if t1 == 0xF:
                    stack.append(imm16_s)
                    pc += 4
                elif t1 == 0x0:
                    stack.append(struct.unpack_from("<d", self.data, pc + 4)[0])
                    pc += 12
                elif t1 == 0x1:
                    stack.append(struct.unpack_from("<f", self.data, pc + 4)[0])
                    pc += 8
                elif t1 in (0x2, 0x4):
                    stack.append(struct.unpack_from("<i", self.data, pc + 4)[0])
                    pc += 8
                elif t1 == 0x6:
                    sidx = struct.unpack_from("<I", self.data, pc + 4)[0]
                    stack.append(strings[sidx])
                    pc += 8
                elif t1 == 0x5:
                    vname, reftype = var_refs[pc]
                    if reftype == 0x00:  # array [inst, index]
                        idx = stack.pop()
                        inst = stack.pop()
                        arr = get_store(inst).get(vname, {})
                        stack.append(arr[idx])
                    else:
                        stack.append(get_store(imm16_s).get(vname, 0))
                    pc += 8
                else:
                    raise NotImplementedError(f"push type {t1:#x}")
            elif op == 0x41:  # pop
                vname, reftype = var_refs[pc]
                if reftype == 0x00:
                    idx = stack.pop()
                    inst = stack.pop()
                    val = stack.pop()
                    get_store(inst).setdefault(vname, {})[idx] = val
                else:
                    val = stack.pop()
                    get_store(imm16_s)[vname] = val
                pc += 8
            elif op == 0x03:  # conv
                t2 = (w >> 20) & 0x0F
                v = stack.pop()
                if t2 == 0x4:
                    stack.append(1 if bool(v) else 0)
                elif t2 == 0x2:
                    stack.append(int(v))
                elif t2 == 0x0:
                    stack.append(float(v))
                else:
                    stack.append(v)
                pc += 4
            elif op == 0x08:  # add
                rhs = stack.pop()
                lhs = stack.pop()
                stack.append(lhs + rhs)
                pc += 4
            elif op == 0x09:  # sub
                rhs = stack.pop()
                lhs = stack.pop()
                stack.append(lhs - rhs)
                pc += 4
            elif op == 0x0A:  # and
                rhs = stack.pop()
                lhs = stack.pop()
                stack.append(1 if (bool(lhs) and bool(rhs)) else 0)
                pc += 4
            elif op == 0x0B:  # or
                rhs = stack.pop()
                lhs = stack.pop()
                stack.append(1 if (bool(lhs) or bool(rhs)) else 0)
                pc += 4
            elif op == 0x0E:  # not
                stack.append(0 if bool(stack.pop()) else 1)
                pc += 4
            elif op in (0x11, 0x12, 0x13, 0x14, 0x15, 0x16):
                rhs = stack.pop()
                lhs = stack.pop()
                res = {
                    0x11: lhs < rhs,
                    0x12: lhs <= rhs,
                    0x13: lhs == rhs,
                    0x14: lhs != rhs,
                    0x15: lhs >= rhs,
                    0x16: lhs > rhs,
                }[op]
                stack.append(1 if res else 0)
                pc += 4
            elif op == 0x9F:  # popz
                stack.pop()
                pc += 4
            elif op == 0x9E:  # exit
                break
            elif op == 0xB7:  # b
                off24 = patch_droid._sign_extend_24(w & 0x00FFFFFF)
                pc += off24 * 4
            elif op == 0xB8:  # bt
                off24 = patch_droid._sign_extend_24(w & 0x00FFFFFF)
                pc += off24 * 4 if bool(stack.pop()) else 4
            elif op == 0xB9:  # bf
                off24 = patch_droid._sign_extend_24(w & 0x00FFFFFF)
                pc += off24 * 4 if not bool(stack.pop()) else 4
            elif op == 0xBB:  # pushenv (skip loop body in tests unless needed)
                off24 = patch_droid._sign_extend_24(w & 0x00FFFFFF)
                stack.pop()
                pc += off24 * 4 + 4
            elif op == 0xDA:  # call
                fname = func_refs[pc]
                # GMS1 pushes args in reverse order (last arg pushed first -> top of stack is arg0)
                args = [stack.pop() for _ in range(imm16_u)]
                calls.append((fname, args))
                fn = fn_map.get(fname)
                ret = fn(*args) if fn is not None else 0
                stack.append(ret)
                pc += 8
            else:
                raise NotImplementedError(f"Opcode {op:#04x} at {pc - start:#04x} in {code_name}")

        if stack:
            raise AssertionError(f"Unbalanced stack at end of {code_name}: {stack}")

        return {
            "builtin": env_builtin,
            "global": env_global,
            "local": env_local,
            "calls": calls,
        }


class TestPatchDroid(unittest.TestCase):
    orig_droid: bytes
    patched_droid: bytes
    vm: MiniGMS1VM

    @classmethod
    def setUpClass(cls) -> None:
        if not INPUT_APK.is_file():
            raise unittest.SkipTest(f"Missing input APK: {INPUT_APK}")
        with zipfile.ZipFile(INPUT_APK, "r") as zf:
            cls.orig_droid = zf.read("assets/game.droid")
        cls.patched_droid = patch_droid.patch_droid_bytes(cls.orig_droid, verify=True)
        cls.vm = MiniGMS1VM(cls.patched_droid)

    def test_full_form_and_chain_verification(self) -> None:
        self.assertEqual(len(self.patched_droid), len(self.orig_droid))
        orig_info = patch_droid.verify_droid(self.orig_droid)
        new_info = patch_droid.verify_droid(self.patched_droid)

        self.assertEqual(new_info["game_name"], "Karoshi")
        self.assertEqual(new_info["chunks"], orig_info["chunks"])
        self.assertEqual(new_info["counts"], orig_info["counts"])
        self.assertEqual(new_info["counts"]["CODE"], 549)
        self.assertEqual(new_info["counts"]["VARI"], 285)
        self.assertEqual(new_info["counts"]["FUNC"], 162)
        self.assertEqual(new_info["counts"]["STRG"], 1798)
        self.assertEqual(new_info["counts"]["TXTR"], 4)
        self.assertEqual(new_info["counts"]["AUDO"], 30)

    def test_cli_patch_and_verify(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            in_path = Path(tmp) / "orig.droid"
            out_path = Path(tmp) / "patched.droid"
            in_path.write_bytes(self.orig_droid)
            rc = patch_droid.main([str(in_path), str(out_path), "--verify"])
            self.assertEqual(rc, 0)
            self.assertEqual(out_path.read_bytes(), self.patched_droid)

    def test_main_menu_layout_hides_more_games(self) -> None:
        spawned: list[tuple[int, int, int]] = []
        res = self.vm.run(
            "gml_Object_objMenu_Create_0",
            builtins={"os_type": 4},
            globals_={"playmusic": 0},
            funcs={
                "os_get_config": lambda: "Google",
                "string": str,
                "html5": lambda: 0,
                "instance_create": lambda x, y, obj: spawned.append((x, y, obj)) or 1000,
                "sound_isplaying": lambda s: 0,
                "sound_play": lambda s: 0,
                "sound_loop": lambda s: 0,
            },
        )
        self.assertEqual(
            spawned,
            [
                (60, 90, 122),   # objM_story
                (60, 140, 124),  # objM_ach
                (260, 90, 125),  # objM_opt
                (260, 140, 126), # objM_cred
                (160, 210, 123), # objM_ware (centered)
                (0, 0, 147),     # objMenuBox
            ],
        )
        obj_ids = {obj for _, _, obj in spawned}
        self.assertNotIn(127, obj_ids, "objM_more must not be spawned")
        self.assertNotIn(128, obj_ids, "objM_exit must not be spawned")
        self.assertNotIn("url_open", {name for name, _ in res["calls"]})

        # Defense-in-depth: objM_more_Alarm_0 never calls url_open on Google config
        more_res = self.vm.run(
            "gml_Object_objM_more_Alarm_0",
            funcs={"os_get_config": lambda: "Google"},
        )
        self.assertNotIn("url_open", {name for name, _ in more_res["calls"]})

    def test_menu_box_dpad_navigation_complete(self) -> None:
        # Expected 2+2+1 transitions for total_coins=10 (Karoshi Ware unlocked)
        expected_unlocked = {
            122: {38: 122, 40: 124, 37: 122, 39: 125},
            124: {38: 122, 40: 123, 37: 124, 39: 126},
            126: {38: 125, 40: 123, 37: 124, 39: 126},
            125: {38: 125, 40: 126, 37: 122, 39: 125},
            123: {38: 124, 40: 123, 37: 124, 39: 126},
        }
        # Expected transitions for total_coins=0 (Karoshi Ware locked)
        expected_locked = {
            122: {38: 122, 40: 124, 37: 122, 39: 125},
            124: {38: 122, 40: 124, 37: 124, 39: 126},
            126: {38: 125, 40: 126, 37: 124, 39: 126},
            125: {38: 125, 40: 126, 37: 122, 39: 125},
        }

        def step_nav(start_target: int, key: int, coins: int) -> int:
            res = self.vm.run(
                "gml_Object_objMenuBox_Step_0",
                builtins={"Target": start_target},
                globals_={"total_coins": coins},
                funcs={
                    "DeviceIsKeypadOpen": lambda: 1,
                    "instance_exists": lambda obj: 0,
                    "keyboard_check_pressed": lambda k: 1 if k == key else 0,
                },
            )
            return res["builtin"]["Target"]

        for coins, table in ((10, expected_unlocked), (0, expected_locked)):
            for src, dir_map in table.items():
                for key, expected_dst in dir_map.items():
                    actual = step_nav(src, key, coins)
                    self.assertEqual(
                        actual,
                        expected_dst,
                        f"coins={coins}, Target={src}, key={key}: got {actual}, expected {expected_dst}",
                    )
                    self.assertNotEqual(actual, 127, "Must never navigate to objM_more")

        # BFS reachability from Story (122)
        for coins, expected_nodes in ((10, {122, 123, 124, 125, 126}), (0, {122, 124, 125, 126})):
            seen = {122}
            q = deque([122])
            while q:
                cur = q.popleft()
                for key in (37, 38, 39, 40):
                    nxt = step_nav(cur, key, coins)
                    if nxt not in seen:
                        seen.add(nxt)
                        q.append(nxt)
            self.assertEqual(seen, expected_nodes)

    def test_button_jump_hidden_in_gamepad_mode_with_quick_tap_next(self) -> None:
        # 1. Live gameplay in gamepad mode (image_index=1): hidden, does NOT latch pressed
        res_play = self.vm.run(
            "gml_Object_objButton_jump_Step_0",
            builtins={"visible": 1, "image_index": 1, "img": 1, "mode": "jump", "pressed": 0},
            funcs={
                "DeviceIsKeypadOpen": lambda: 1,
                "keyboard_check_pressed": lambda k: 1 if k == 32 else 0,
                "mouse_check_button_pressed": lambda b: 0,
                "mouse_check_button_released": lambda b: 0,
                "collision_point": lambda *a: 0,
            },
        )
        self.assertEqual(res_play["builtin"]["visible"], 0)
        self.assertEqual(res_play["builtin"]["pressed"], 0)

        # 2. Cutscene / death / ending "next" button in gamepad mode (image_index=3):
        #    stays invisible (visible=0), yet single-frame Cross tap advances after 5 frames!
        state = {"visible": 1, "image_index": 3, "img": 3, "mode": "next", "pressed": 0}
        next_level_called = 0

        def on_next_level() -> int:
            nonlocal next_level_called
            next_level_called += 1
            return 0

        for frame in range(5):
            res = self.vm.run(
                "gml_Object_objButton_jump_Step_0",
                builtins=state,
                funcs={
                    "DeviceIsKeypadOpen": lambda: 1,
                    "keyboard_check_pressed": lambda k, f=frame: 1 if (f == 0 and k == 32) else 0,
                    "mouse_check_button_pressed": lambda b: 0,
                    "mouse_check_button_released": lambda b: 0,
                    "collision_point": lambda *a: 0,
                    "next_level": on_next_level,
                },
            )
            state = res["builtin"]
            self.assertEqual(state["visible"], 0, f"objButton_jump became visible on frame {frame}")
        self.assertEqual(next_level_called, 1)

        # 3. Touch mode (DeviceIsKeypadOpen() == 0): remains visible
        res_touch = self.vm.run(
            "gml_Object_objButton_jump_Step_0",
            builtins={"visible": 0, "image_index": 1, "img": 1, "mode": "jump", "pressed": 0},
            funcs={
                "DeviceIsKeypadOpen": lambda: 0,
                "keyboard_check_pressed": lambda k: 0,
                "mouse_check_button_pressed": lambda b: 0,
                "mouse_check_button_released": lambda b: 0,
                "collision_point": lambda *a: 0,
            },
        )
        self.assertEqual(res_touch["builtin"]["visible"], 1)

    def test_prompt_strings_patched(self) -> None:
        overlay_lines = "\n".join(
            patch_droid.disasm_code_by_name(self.patched_droid, "gml_Object_objOverlay_Draw_0")
        )
        self.assertIn("'Paused#Press Button'", overlay_lines)
        self.assertNotIn("'Paused#Tap to Resume'", overlay_lines)

        load_lines = "\n".join(
            patch_droid.disasm_code_by_name(self.patched_droid, "gml_Object_objLoadScreen_Draw_0")
        )
        self.assertIn("'press any button to skip'", load_lines)
        self.assertNotIn("'press any key to skip loading'", load_lines)

    def test_kware_dont_move_registers_vk_space(self) -> None:
        kware_lines = "\n".join(
            patch_droid.disasm_code_by_name(self.patched_droid, "gml_Object_objKware_time_Step_0")
        )
        self.assertIn("push.s ' '", kware_lines)
        self.assertNotIn("push.s 'X'", kware_lines)

        def run_step(held_key: int) -> int:
            res = self.vm.run(
                "gml_Object_objKware_time_Step_0",
                builtins={"s": 0, "s_max": 20, "slots": 5, "alarm": {0: 100}},
                globals_={"paused": 0, "dead": {1: 0}, "player_moved": 0},
                funcs={
                    "ord": lambda s: ord(s),
                    "keyboard_check": lambda k: 1 if k == held_key else 0,
                },
            )
            return res["global"]["player_moved"]

        self.assertEqual(run_step(32), 1, "vk_space (32) must register as moving")
        self.assertEqual(run_step(37), 1, "vk_left (37) must register as moving")
        self.assertEqual(run_step(39), 1, "vk_right (39) must register as moving")
        self.assertEqual(run_step(88), 0, "ord('X') (88) should no longer be checked")

    def test_restart_achievement_check_uses_ge(self) -> None:
        lines = patch_droid.disasm_code_by_name(
            self.patched_droid, "gml_Object_objButton_restart_Step_0"
        )
        ge_after_50 = 0
        eq_after_50 = 0
        for i in range(len(lines) - 1):
            if "push.e 50" in lines[i]:
                if "cmp_GE.i.v" in lines[i + 1]:
                    ge_after_50 += 1
                elif "cmp_EQ.i.v" in lines[i + 1]:
                    eq_after_50 += 1
        self.assertEqual(ge_after_50, 2)
        self.assertEqual(eq_after_50, 0)


class TestPrepareApk(unittest.TestCase):
    def test_prepare_apk_strips_and_stores_correctly(self) -> None:
        if not INPUT_APK.is_file():
            raise unittest.SkipTest(f"Missing input APK: {INPUT_APK}")

        with tempfile.TemporaryDirectory() as tmp:
            out_apk = Path(tmp) / "game.apk"
            rc = prepare_apk.main([str(INPUT_APK), str(out_apk)])
            self.assertEqual(rc, 0)
            self.assertTrue(out_apk.is_file())

            with zipfile.ZipFile(out_apk, "r") as zf:
                self.assertIsNone(zf.testzip())
                names = zf.namelist()
                self.assertEqual(tuple(names), prepare_apk.KEEP_ENTRIES)

                for zi in zf.infolist():
                    self.assertEqual(
                        zi.compress_type,
                        zipfile.ZIP_STORED,
                        f"{zi.filename} must be ZIP_STORED",
                    )

                # Stripped files must not be present
                for forbidden in (
                    "lib/armeabi-v7a/libopenal.so",
                    "lib/armeabi/libyoyo.so",
                    "lib/x86/libyoyo.so",
                    "lib/mips/libyoyo.so",
                    "lib/mips-r2/libyoyo.so",
                    "lib/mips-r2-sf/libyoyo.so",
                    "classes.dex",
                    "res/raw/mraid.js",
                    "assets/Settings.html",
                    "META-INF/MANIFEST.MF",
                ):
                    self.assertNotIn(forbidden, names)

                # Embedded game.droid must be patched and valid
                embedded = zf.read("assets/game.droid")
                info = patch_droid.verify_droid(embedded)
                self.assertEqual(info["counts"]["CODE"], 549)
                overlay_lines = "\n".join(
                    patch_droid.disasm_code_by_name(embedded, "gml_Object_objOverlay_Draw_0")
                )
                self.assertIn("'Paused#Press Button'", overlay_lines)


if __name__ == "__main__":
    unittest.main()
