/* gamepad.c -- PS Vita physical controls & GMS1 v10 gamepad compatibility layer
 *
 * Copyright (C) 2022 Rinnegatamante
 * Copyright (C) 2022 JohnnyonFlame
 *
 * This software may be modified and distributed under the terms
 * of the MIT license.  See the LICENSE file for details.
 */

#include <vitasdk.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>

#include "main.h"
#include "so_util.h"

// ~35% radial/axis deadzone for left analog stick -> D-pad emulation
#define KAROSHI_ANALOG_DEADZONE 45

extern so_module yoyoloader_mod;
extern int platTarget;
extern char fake_env[0x1000];

int (*YYGetInt32)(void *args, int idx);
static int (*CreateDsMap)(int a1, char *type, int a3, int a4, char *desc, char *type2, double id, int a8);
static void (*GamepadUpdateM)(void);
static void (*ProcessVirtualKeys)(void);
static void (*IO_UpdateM)(void);
static void (*CreateAsynEventWithDSMap)(int dsMap, int a2);
// Karoshi GMS1 v10 KeyEvent signature: KeyEvent(JNIEnv *env, jclass clazz, jint action, jint keycode)
// action: 0 = KEY_DOWN, 1 = KEY_UP
static void (*Java_com_yoyogames_runner_RunnerJNILib_KeyEvent)(void *env, int obj, int action, int keycode);
extern void (*Function_Add)(const char *name, intptr_t func, int argc, char ret);
static int *g_MousePosX, *g_MousePosY;

// Android KeyEvent keycodes translated by libyoyo.so's table at 0x16c804:
//   4   (KEYCODE_BACK)       -> GMS 8   (vk_backspace: Back / Quit to Level Select / Exit dialog)
//   19  (DPAD_UP)            -> GMS 38  (vk_up)
//   20  (DPAD_DOWN)          -> GMS 40  (vk_down)
//   21  (DPAD_LEFT)          -> GMS 37  (vk_left)
//   22  (DPAD_RIGHT)         -> GMS 39  (vk_right)
//   23  (DPAD_CENTER)        -> GMS 32  (vk_space: Jump / Confirm / Next)
//   44  (KEYCODE_P, patched) -> GMS 80  ('P': Pause)
//   99  (BUTTON_X)           -> GMS 83  ('S')
//   100 (BUTTON_Y)           -> GMS 84  ('T': Level 47 Giant Triangle)
//   102 (BUTTON_L1)          -> GMS 76  ('L': Hold L+R to Restart)
//   103 (BUTTON_R1)          -> GMS 82  ('R': Hold L+R to Restart)
enum {
	KKEY_UP = 0,
	KKEY_DOWN,
	KKEY_LEFT,
	KKEY_RIGHT,
	KKEY_CROSS,
	KKEY_CIRCLE,
	KKEY_SQUARE,
	KKEY_TRIANGLE,
	KKEY_L1,
	KKEY_R1,
	KKEY_PAUSE,
	KKEY_COUNT
};

static const int karoshi_android_keycodes[KKEY_COUNT] = {
	19,  // KKEY_UP       -> vk_up
	20,  // KKEY_DOWN     -> vk_down
	21,  // KKEY_LEFT     -> vk_left
	22,  // KKEY_RIGHT    -> vk_right
	23,  // KKEY_CROSS    -> vk_space
	4,   // KKEY_CIRCLE   -> vk_backspace
	99,  // KKEY_SQUARE   -> 'S'
	100, // KKEY_TRIANGLE -> 'T'
	102, // KKEY_L1       -> 'L'
	103, // KKEY_R1       -> 'R'
	44,  // KKEY_PAUSE    -> 'P' (patched into libyoyo.so keycode table)
};

static uint8_t karoshi_key_state[KKEY_COUNT];

static int safe_yy_get_int32(void *args, int idx) {
	if (YYGetInt32)
		return YYGetInt32(args, idx);
	if (!args)
		return 0;
	const gms_rvalue_t *rv = (const gms_rvalue_t *)args;
	return (int)rv[idx].val;
}

int is_gamepad_connected(int id) {
	return id == 0 ? 1 : 0;
}

// GMS1 v10 built-in variable getter: bool GET_YoYo_GetPlatform(CInstance *self, int idx, RValue *out)
int GetPlatformInstance(void *self, int n, gms_rvalue_t *out) {
	(void)self;
	(void)n;
	out->kind = GMS_VALUE_REAL;
	out->str = NULL;
	switch (platTarget) {
	case 1: // Windows
		out->val = 0.0;
		break;
	case 2: // PS4
		out->val = 14.0;
		break;
	default: // Android
		out->val = 4.0;
		break;
	}
	return 1;
}

static void mouse_set(gms_rvalue_t *ret, void *self, void *other, int argc, gms_rvalue_t *args) {
	(void)ret; (void)self; (void)other; (void)argc;
	if (g_MousePosX)
		*g_MousePosX = safe_yy_get_int32(args, 0);
	if (g_MousePosY)
		*g_MousePosY = safe_yy_get_int32(args, 1);
}

static void mouse_get_x(gms_rvalue_t *ret, void *self, void *other, int argc, gms_rvalue_t *args) {
	(void)self; (void)other; (void)argc; (void)args;
	ret->kind = GMS_VALUE_REAL;
	ret->str = NULL;
	ret->val = g_MousePosX ? (double)*g_MousePosX : 0.0;
}

static void mouse_get_y(gms_rvalue_t *ret, void *self, void *other, int argc, gms_rvalue_t *args) {
	(void)self; (void)other; (void)argc; (void)args;
	ret->kind = GMS_VALUE_REAL;
	ret->str = NULL;
	ret->val = g_MousePosY ? (double)*g_MousePosY : 0.0;
}

static void GamePadRestart(void) {
	if (CreateDsMap && CreateAsynEventWithDSMap) {
		int dsMap = CreateDsMap(2, "event_type", 0, 0, "gamepad discovered", "pad_index", 0.0, 0);
		CreateAsynEventWithDSMap(dsMap, 0x4B);
	}
}

void GamePadUpdate(void) {
	if (!Java_com_yoyogames_runner_RunnerJNILib_KeyEvent)
		return;

	SceCtrlData pad;
	memset(&pad, 0, sizeof(pad));
	sceCtrlPeekBufferPositiveExt2(0, &pad, 1);

	int analog_up    = pad.ly < (127 - KAROSHI_ANALOG_DEADZONE);
	int analog_down  = pad.ly > (127 + KAROSHI_ANALOG_DEADZONE);
	int analog_left  = pad.lx < (127 - KAROSHI_ANALOG_DEADZONE);
	int analog_right = pad.lx > (127 + KAROSHI_ANALOG_DEADZONE);

	int l1_down  = (pad.buttons & SCE_CTRL_L1) != 0;
	int r1_down  = (pad.buttons & SCE_CTRL_R1) != 0;
	int sel_down = (pad.buttons & SCE_CTRL_SELECT) != 0;

	// Select acts as a single-button Restart by contributing to both L1 ('L') and R1 ('R').
	// Combining via logical OR ensures releasing Select does not prematurely release L1/R1 if held,
	// and releasing L1/R1 does not prematurely release Select.
	uint8_t next_state[KKEY_COUNT] = {
		[KKEY_UP]       = (uint8_t)(((pad.buttons & SCE_CTRL_UP) != 0) || analog_up),
		[KKEY_DOWN]     = (uint8_t)(((pad.buttons & SCE_CTRL_DOWN) != 0) || analog_down),
		[KKEY_LEFT]     = (uint8_t)(((pad.buttons & SCE_CTRL_LEFT) != 0) || analog_left),
		[KKEY_RIGHT]    = (uint8_t)(((pad.buttons & SCE_CTRL_RIGHT) != 0) || analog_right),
		[KKEY_CROSS]    = (uint8_t)((pad.buttons & SCE_CTRL_CROSS) != 0),
		[KKEY_CIRCLE]   = (uint8_t)((pad.buttons & SCE_CTRL_CIRCLE) != 0),
		[KKEY_SQUARE]   = (uint8_t)((pad.buttons & SCE_CTRL_SQUARE) != 0),
		[KKEY_TRIANGLE] = (uint8_t)((pad.buttons & SCE_CTRL_TRIANGLE) != 0),
		[KKEY_L1]       = (uint8_t)(l1_down || sel_down),
		[KKEY_R1]       = (uint8_t)(r1_down || sel_down),
		[KKEY_PAUSE]    = (uint8_t)((pad.buttons & SCE_CTRL_START) != 0),
	};

	for (int k = 0; k < KKEY_COUNT; k++) {
		if (next_state[k] != karoshi_key_state[k]) {
			karoshi_key_state[k] = next_state[k];
			// action: 0 = down, 1 = up
			Java_com_yoyogames_runner_RunnerJNILib_KeyEvent(
				fake_env, 0, next_state[k] ? 0 : 1, karoshi_android_keycodes[k]);
		}
	}
}

static void IO_Update(void) {
	if (IO_UpdateM)
		IO_UpdateM();
	if (GamepadUpdateM)
		GamepadUpdateM();
	if (ProcessVirtualKeys)
		ProcessVirtualKeys();
}

void patch_gamepad(const char *game_name) {
	(void)game_name;
	IO_UpdateM = (void (*)(void))so_symbol(&yoyoloader_mod, "_Z10IO_UpdateMv");
	GamepadUpdateM = (void (*)(void))so_symbol(&yoyoloader_mod, "_Z14GamepadUpdateMv");
	ProcessVirtualKeys = (void (*)(void))so_symbol(&yoyoloader_mod, "_Z18ProcessVirtualKeysv");
	CreateDsMap = (int (*)(int, char *, int, int, char *, char *, double, int))so_symbol(&yoyoloader_mod, "_Z11CreateDsMapiz");
	CreateAsynEventWithDSMap = (void (*)(int, int))so_symbol(&yoyoloader_mod, "_Z24CreateAsynEventWithDSMapii");
	Java_com_yoyogames_runner_RunnerJNILib_KeyEvent =
		(void (*)(void *, int, int, int))so_symbol(&yoyoloader_mod, "Java_com_yoyogames_runner_RunnerJNILib_KeyEvent");

	uintptr_t gp_restart = so_symbol(&yoyoloader_mod, "_Z14GamePadRestartv");
	if (gp_restart)
		hook_addr(gp_restart, (uintptr_t)GamePadRestart);

	uintptr_t io_update = so_symbol(&yoyoloader_mod, "_Z9IO_Updatev");
	if (io_update)
		hook_addr(io_update, (uintptr_t)IO_Update);

	YYGetInt32 = (int (*)(void *, int))so_symbol(&yoyoloader_mod, "_Z10YYGetInt32PK6RValuei");
	g_MousePosX = (int *)so_symbol(&yoyoloader_mod, "g_MousePosX");
	g_MousePosY = (int *)so_symbol(&yoyoloader_mod, "g_MousePosY");

	if (Function_Add && g_MousePosX && g_MousePosY) {
		Function_Add("display_mouse_set", (intptr_t)mouse_set, 2, 0);
		Function_Add("window_mouse_set", (intptr_t)mouse_set, 2, 0);
		Function_Add("display_mouse_get_x", (intptr_t)mouse_get_x, 1, 0);
		Function_Add("display_mouse_get_y", (intptr_t)mouse_get_y, 1, 0);
		Function_Add("window_mouse_get_x", (intptr_t)mouse_get_x, 1, 0);
		Function_Add("window_mouse_get_y", (intptr_t)mouse_get_y, 1, 0);
	}

	memset(karoshi_key_state, 0, sizeof(karoshi_key_state));
	debugPrintf("Gamepad controls initialized (KeyEvent=%p, IO_UpdateM=%p, ProcessVirtualKeys=%p)\n",
		(void *)Java_com_yoyogames_runner_RunnerJNILib_KeyEvent,
		(void *)IO_UpdateM,
		(void *)ProcessVirtualKeys);
}
