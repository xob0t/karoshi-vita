#ifndef __MAIN_H__
#define __MAIN_H__

#include <psp2/touch.h>
#include "config.h"
#include "so_util.h"

extern so_module yoyoloader_mod;

int debugPrintf(const char *text, ...);
void debug_flush(void);

int ret0(void);
int worker_thread_cpu_mask(void);

// Debug request files in ux0:data/gms/shared, polled off the game thread (screenshot.c)
enum {
	DEBUG_REQUEST_SCREENSHOT,
	DEBUG_REQUEST_COUNT
};
int debug_request_take(int id, char *text, int size);

int sceKernelChangeThreadCpuAffinityMask(SceUID thid, int cpuAffinityMask);

// GMS1 bytecode v10 (2012 Android runner) RValue layout (16 bytes):
//   +0: int kind   (0 = VALUE_REAL, 1 = VALUE_STRING)
//   +4: char *str  (direct NUL-terminated C string pointer)
//   +8: double val (IEEE-754 double)
typedef struct gms_rvalue_t {
	int kind;
	char *str;
	double val;
} gms_rvalue_t;

typedef struct gms_rvalue_array_t {
	int length;
	gms_rvalue_t *data;
} gms_rvalue_array_t;

enum {
	GMS_VALUE_REAL = 0,
	GMS_VALUE_STRING = 1,
};

enum {
	TOUCH_DOWN,
	TOUCH_UP,
	TOUCH_MOVE
};

#endif
