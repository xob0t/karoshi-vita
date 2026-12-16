/*
 * screenshot.c
 *
 * Debug-mode remote screenshots: when ux0:data/gms/shared/screenshot.req exists, the
 * currently displayed framebuffer is dumped to screenshot.raw (12-byte header with
 * width, height and pitch, followed by ABGR8888 pixels) and the request is removed.
 */

#include <vitasdk.h>
#include <stdlib.h>

#include "file_replace.h"
#include "main.h"

#define SCREENSHOT_REQ "ux0:data/gms/shared/screenshot.req"
#define SCREENSHOT_OUT "ux0:data/gms/shared/screenshot.raw"
#define SCREENSHOT_TMP "ux0:data/gms/shared/screenshot.tmp"
#define SCREENSHOT_BAK "ux0:data/gms/shared/screenshot.bak"
#define DEBUG_REQUEST_POLL_US 500000

extern int debugMode;

static const char *const debug_request_paths[DEBUG_REQUEST_COUNT] = {
	SCREENSHOT_REQ,
};
static char debug_request_text[DEBUG_REQUEST_COUNT][64];
static volatile int debug_request_pending[DEBUG_REQUEST_COUNT];
static void *volatile shot_pixels;
static uint32_t shot_header[3];

static void screenshot_write(void) {
	SceUID fd = sceIoOpen(SCREENSHOT_TMP, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
	if (fd >= 0) {
		int size = (int)(shot_header[2] * shot_header[1] * 4);
		int ok = sceIoWrite(fd, shot_header, sizeof(shot_header)) == sizeof(shot_header) &&
			sceIoWrite(fd, shot_pixels, size) == size;
		if (sceIoClose(fd) < 0)
			ok = 0;
		if (!ok || replace_file(SCREENSHOT_TMP, SCREENSHOT_OUT, SCREENSHOT_BAK) < 0) {
			remove_if_present(SCREENSHOT_TMP);
			debugPrintf("Could not replace %s\n", SCREENSHOT_OUT);
		}
	}
	free(shot_pixels);
	__sync_synchronize();
	shot_pixels = NULL;
}

static int debug_request_thread(SceSize args, void *argp) {
	(void)args;
	(void)argp;
	for (;;) {
		if (shot_pixels) {
			__sync_synchronize();
			screenshot_write();
		}
		for (int i = 0; i < DEBUG_REQUEST_COUNT; i++) {
			if (debug_request_pending[i])
				continue;
			SceIoStat st;
			if (sceIoGetstat(debug_request_paths[i], &st) < 0)
				continue;
			sceClibMemset(debug_request_text[i], 0, sizeof(debug_request_text[i]));
			SceUID fd = sceIoOpen(debug_request_paths[i], SCE_O_RDONLY, 0);
			if (fd >= 0) {
				sceIoRead(fd, debug_request_text[i], sizeof(debug_request_text[i]) - 1);
				sceIoClose(fd);
			}
			sceIoRemove(debug_request_paths[i]);
			__sync_synchronize();
			debug_request_pending[i] = 1;
		}
		for (int waited = 0; waited < DEBUG_REQUEST_POLL_US && !shot_pixels; waited += 10000)
			sceKernelDelayThread(10000);
	}
	return 0;
}

int debug_request_take(int id, char *text, int size) {
	static int started;
	if (!started) {
		started = 1;
		SceUID thid = sceKernelCreateThread("Debug Requests", debug_request_thread, 0x10000100, 0x4000, 0,
			worker_thread_cpu_mask(), NULL);
		int ret = thid >= 0 ? sceKernelStartThread(thid, 0, NULL) : thid;
		if (ret < 0) {
			debugPrintf("[DBGREQ] could not start the request thread: 0x%08X\n", ret);
			if (thid >= 0)
				sceKernelDeleteThread(thid);
		}
	}
	if (!debug_request_pending[id])
		return 0;
	__sync_synchronize();
	if (text && size > 0) {
		sceClibStrncpy(text, debug_request_text[id], size);
		text[size - 1] = 0;
	}
	__sync_synchronize();
	debug_request_pending[id] = 0;
	return 1;
}

void screenshot_check(void) {
	if (!debugMode)
		return;
	if (shot_pixels || !debug_request_take(DEBUG_REQUEST_SCREENSHOT, NULL, 0))
		return;

	SceDisplayFrameBuf fb;
	sceClibMemset(&fb, 0, sizeof(fb));
	fb.size = sizeof(fb);
	if (sceDisplayGetFrameBuf(&fb, SCE_DISPLAY_SETBUF_NEXTFRAME) < 0 || !fb.base)
		return;
	void *pixels = malloc((size_t)fb.pitch * fb.height * 4);
	if (!pixels)
		return;
	sceClibMemcpy(pixels, fb.base, (size_t)fb.pitch * fb.height * 4);
	shot_header[0] = fb.width;
	shot_header[1] = fb.height;
	shot_header[2] = fb.pitch;
	__sync_synchronize();
	shot_pixels = pixels;
}
