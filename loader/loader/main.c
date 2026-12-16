/* main.c -- YoYo Loader for Karoshi (PS Vita)
 *
 * Copyright (C) 2021 Andy Nguyen
 * Copyright (C) 2025 Rinnegatamante
 *
 * This software may be modified and distributed under the terms
 * of the MIT license.  See the LICENSE file for details.
 */
#define _POSIX_TIMERS
#include <vitasdk.h>
#include <kubridge.h>
#include <vitashark.h>
#include <vitaGL.h>
#include <zlib.h>

#define AL_ALEXT_PROTOTYPES
#include <AL/alext.h>
#include <AL/efx.h>

#include <sys/types.h>
#include <sys/socket.h>
#include <netdb.h>
#include <arpa/inet.h>

#include <dirent.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <malloc.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <pthread.h>
#include <wchar.h>
#include <wctype.h>
#include <locale.h>

#include <math.h>
#include <math_neon.h>

#include <errno.h>
#include <ctype.h>
#include <setjmp.h>
#include <sys/time.h>
#include <sys/stat.h>

#include "main.h"
#include "config.h"
#include "dialog.h"
#include "hooks.h"
#include "karoshi_trophies.h"
#include "so_util.h"
#include "sha1.h"
#include "unzip.h"
#include "yyl_config.h"
#include "log_format.h"
#include "openal_patch.h"

#define STBI_MALLOC vglMalloc
#define STBI_REALLOC vglRealloc
#define STBI_FREE vglFree
#define STB_IMAGE_IMPLEMENTATION
#define STB_ONLY_PNG
#include "stb_image.h"

static volatile int boot_power_ticks = 1;

extern void audio_player_play(const char *path, int loop);
extern void audio_player_stop(void);
extern void audio_player_pause(void);
extern void audio_player_resume(void);
extern void audio_player_set_volume(float vol);
extern int audio_player_is_playing(void);
extern int is_gamepad_connected(int id);
extern void mem_profiler(void *framebuf);
extern void screenshot_check(void);
extern void patch_gamepad(const char *game_name);
extern void GamePadUpdate(void);
extern int GetPlatformInstance(void *self, int n, gms_rvalue_t *out);
extern int maximizeMem;

int screen_w = 960, screen_h = 544;

// Karoshi-friendly defaults (overridable in ux0:data/gms/karoshi/yyl.cfg)
int forceGL1 = 1;         // Karoshi libyoyo.so links libGLESv1_CM.so
int forceBilinear = 0;    // Crisp nearest-neighbor pixel art by default
int forceSplashSkip = 1;  // showSplash=0 by default
int platTarget = 0;       // Android (os_type == 4)
int debugMode = 0;
int mem_overlay = 0;
int disableAudio = 0;     // useAudio=1 by default
int touch_enabled = 0;    // touch=0 by default; physical controls cover 100% of game
int uncached_mem = 0;
int double_buffering = 0;
int squeeze_mem = 0;

int ime_active = 0;
int msg_active = 0;
int msg_index = 0;
int ime_index = 0;

void (*Function_Add)(const char *name, intptr_t func, int argc, char ret);
int (*Java_com_yoyogames_runner_RunnerJNILib_CreateVersionDSMap)(
	void *env, int a2, int sdk_ver, char *release_version, char *model, char *device,
	char *manufacturer, char *cpu_abi, char *cpu_abi2, char *bootloader, char *board,
	char *version, char *region, char *version_name, int has_keyboard);
void (*Java_com_yoyogames_runner_RunnerJNILib_TouchEvent)(void *env, int a2, int type, int id, float x, float y);

uint8_t *g_fNoAudio = NULL;
uint32_t *g_IOFrameCount = NULL;
char **g_pWorkingDirectory = NULL;
int *g_TextureScale = NULL;

double jni_double = 0.0;

char data_path[256];
char data_path_root[256];
char apk_path[256];
char gxp_path[256];

static int __stack_chk_guard_fake = 0x42424242;
static char fake_vm[0x1000];
char fake_env[0x1000];

so_module yoyoloader_mod;

void *__wrap_memcpy(void *dest, const void *src, size_t n) {
	return sceClibMemcpy(dest, src, n);
}

void *__wrap_memmove(void *dest, const void *src, size_t n) {
	return sceClibMemmove(dest, src, n);
}

void *__wrap_memset(void *s, int c, size_t n) {
	return sceClibMemset(s, c, n);
}

static int file_exists(const char *path) {
	SceIoStat stat;
	return sceIoGetstat(path, &stat) >= 0;
}

static void recursive_mkdir(char *dir) {
	char *p = dir;
	while (p) {
		char *p2 = strstr(p, "/");
		if (p2) {
			p2[0] = 0;
			sceIoMkdir(dir, 0777);
			p = p2 + 1;
			p2[0] = '/';
		} else {
			break;
		}
	}
}

static int read_file_range(const char *path, uint64_t offset, uint8_t *buf, uint64_t size) {
	SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0777);
	if (fd < 0)
		return -1;
	if (sceIoLseek(fd, (SceOff)offset, SCE_SEEK_SET) != (SceOff)offset) {
		sceIoClose(fd);
		return -1;
	}
	uint64_t done = 0;
	while (done < size) {
		uint32_t chunk = (size - done > 4 * 1024 * 1024) ? (4 * 1024 * 1024) : (uint32_t)(size - done);
		int r = sceIoRead(fd, &buf[done], chunk);
		if (r <= 0)
			break;
		done += (uint64_t)r;
	}
	return (sceIoClose(fd) >= 0 && done == size) ? 0 : -1;
}

static int read_runner_entry(unzFile apk, void *buffer, size_t size) {
	size_t done = 0;
	while (done < size) {
		int got = unzReadCurrentFile(apk, (char *)buffer + done, (unsigned)(size - done));
		if (got <= 0)
			return -1;
		done += (size_t)got;
	}
	return 0;
}

// Core affinity: game thread on core 1, background workers on cores 0 and 2
#define GAME_THREAD_CPU_MASK   (0x10000 << 1)
#define WORKER_THREAD_CPU_MASK (0x70000 & ~GAME_THREAD_CPU_MASK)

int worker_thread_cpu_mask(void) {
	return WORKER_THREAD_CPU_MASK;
}

// --- Buffered background logger (ux0:data/gms/shared/yyl.log) ---

#define LOG_DIR "ux0:data/gms/shared/"
#define LOG_PATH LOG_DIR "yyl.log"
#define LOG_PART_PATH LOG_DIR "yyl.1.log"
#define LOG_OLD_PATH LOG_DIR "yyl.old.log"
#define LOG_OLD_PART_PATH LOG_DIR "yyl.old.1.log"
#define LOG_BUF_SIZE (64 * 1024)
#define LOG_FILE_CAP (1024 * 1024)

int log_setting = 1;
int log_enabled = 1;
static int log_file_bytes = 0;
static char log_buf[LOG_BUF_SIZE];
static char log_flush_buf[LOG_BUF_SIZE];
static int log_len = 0;
static SceKernelLwMutexWork log_mutex;
static SceKernelLwMutexWork log_flush_mutex;
static SceKernelLwMutexWork android_log_mutex;
static pthread_once_t log_once = PTHREAD_ONCE_INIT;
static int log_ready = 0;
static int log_sync = 0;
static int log_truncate = 0;
static unsigned log_dropped_lines = 0;

static int log_write_all(SceUID fd, const char *data, int len) {
	int written = 0;
	while (written < len) {
		int n = sceIoWrite(fd, data + written, len - written);
		if (n <= 0)
			break;
		written += n;
	}
	return written;
}

static int log_move(const char *from, const char *to) {
	sceIoRemove(to);
	return sceIoRename(from, to);
}

void debug_flush(void) {
	if (!__atomic_load_n(&log_ready, __ATOMIC_ACQUIRE))
		return;
	sceKernelLockLwMutex(&log_flush_mutex, 1, NULL);
	sceKernelLockLwMutex(&log_mutex, 1, NULL);
	int len = log_len;
	sceClibMemcpy(log_flush_buf, log_buf, len);
	log_len = 0;
	unsigned dropped = log_dropped_lines;
	log_dropped_lines = 0;
	sceKernelUnlockLwMutex(&log_mutex, 1);
	if (len || dropped) {
		char note[160];
		int note_len = 0;
		if (!debugMode && log_file_bytes && log_file_bytes + len > LOG_FILE_CAP) {
			int r = log_move(LOG_PATH, LOG_PART_PATH);
			if (r < 0)
				log_truncate = 1;
			note_len = snprintf(note, sizeof(note), r < 0 ?
				"[LOG] log size limit reached; truncated yyl.log (0x%08X)\n" :
				"[LOG] log size limit reached; rotated to yyl.1.log\n", r);
			log_file_bytes = 0;
		}
		if (dropped && note_len < (int)sizeof(note) - 1)
			note_len += snprintf(note + note_len, sizeof(note) - (size_t)note_len,
				"[LOG] %u lines not logged: buffer full\n", dropped);
		if (note_len > (int)sizeof(note) - 1)
			note_len = (int)sizeof(note) - 1;
		int flags = SCE_O_WRONLY | SCE_O_CREAT | (log_truncate ? SCE_O_TRUNC : SCE_O_APPEND);
		log_truncate = 0;
		SceUID fd = sceIoOpen(LOG_PATH, flags, 0777);
		if (fd >= 0) {
			if (note_len > 0)
				log_file_bytes += log_write_all(fd, note, note_len);
			int written = log_write_all(fd, log_flush_buf, len);
			log_file_bytes += written;
			sceIoClose(fd);
		}
	}
	sceKernelUnlockLwMutex(&log_flush_mutex, 1);
}

static int log_writer_thread(SceSize args, void *argp) {
	(void)args;
	(void)argp;
	for (;;) {
		sceKernelDelayThread(500 * 1000);
		debug_flush();
	}
	return 0;
}

static void log_init(void) {
	if (sceKernelCreateLwMutex(&log_mutex, "log mutex", 0, 0, NULL) < 0)
		return;
	if (sceKernelCreateLwMutex(&log_flush_mutex, "log flush mutex", 0, 0, NULL) < 0) {
		sceKernelDeleteLwMutex(&log_mutex);
		return;
	}
	if (sceKernelCreateLwMutex(&android_log_mutex, "android log mutex", 0, 0, NULL) < 0) {
		sceKernelDeleteLwMutex(&log_flush_mutex);
		sceKernelDeleteLwMutex(&log_mutex);
		return;
	}
	SceUID thid = sceKernelCreateThread("Log Writer", log_writer_thread, 0x10000100, 0x4000, 0,
		WORKER_THREAD_CPU_MASK, NULL);
	if (thid < 0 || sceKernelStartThread(thid, 0, NULL) < 0) {
		if (thid >= 0)
			sceKernelDeleteThread(thid);
		if (debugMode)
			log_sync = 1;
		else
			log_enabled = 0;
	}
	if (!debugMode) {
		SceIoStat st;
		if (log_move(LOG_PATH, LOG_OLD_PATH) < 0 && sceIoGetstat(LOG_PATH, &st) >= 0)
			log_truncate = 1;
		log_move(LOG_PART_PATH, LOG_OLD_PART_PATH);
	}
	__atomic_store_n(&log_ready, 1, __ATOMIC_RELEASE);
}

static int log_available(void) {
	if (!__atomic_load_n(&log_ready, __ATOMIC_ACQUIRE))
		pthread_once(&log_once, log_init);
	return __atomic_load_n(&log_ready, __ATOMIC_ACQUIRE);
}

static int log_formatf(char *out, int cap, const char *fmt, ...) {
	va_list list;
	va_start(list, fmt);
	int n = log_format(out, cap, fmt, list);
	va_end(list);
	if (n < 0) {
		va_start(list, fmt);
		n = vsnprintf(out, (size_t)cap, fmt, list);
		va_end(list);
	}
	return n;
}

int debugPrintf(const char *text, ...) {
	if (!log_enabled || !log_available())
		return 0;

	va_list list;
	char local[1024], *string = local;
	uint32_t ms = sceKernelGetProcessTimeLow() / 1000;
	int prefix = log_formatf(local, (int)sizeof(local), "[%5u.%03u] ", ms / 1000, ms % 1000);
	va_start(list, text);
	int body = log_format(local + prefix, (int)sizeof(local) - prefix, text, list);
	va_end(list);
	if (body < 0) {
		va_start(list, text);
		body = vsnprintf(local + prefix, sizeof(local) - (size_t)prefix, text, list);
		va_end(list);
	}
	if (body < 0)
		return 0;
	int len = prefix + (body < 0x7fff - prefix ? body : 0x7fff - prefix);
	if (len >= (int)sizeof(local)) {
		string = malloc((size_t)len + 1);
		if (string) {
			memcpy(string, local, (size_t)prefix);
			va_start(list, text);
			body = vsnprintf(string + prefix, (size_t)(len + 1 - prefix), text, list);
			va_end(list);
			if (body < 0) {
				free(string);
				return 0;
			}
			if (body < len - prefix)
				len = prefix + body;
		} else {
			string = local;
			len = (int)sizeof(local) - 1;
		}
	}
	sceKernelLockLwMutex(&log_mutex, 1, NULL);
	if (!debugMode && log_len + len > LOG_BUF_SIZE) {
		log_dropped_lines++;
		sceKernelUnlockLwMutex(&log_mutex, 1);
		if (string != local)
			free(string);
		return 0;
	}
	while (log_len + len > LOG_BUF_SIZE) {
		sceKernelUnlockLwMutex(&log_mutex, 1);
		debug_flush();
		sceKernelLockLwMutex(&log_mutex, 1, NULL);
	}
	sceClibMemcpy(&log_buf[log_len], string, len);
	log_len += len;
	hooks_note_log(string + prefix, len - prefix);
	sceKernelUnlockLwMutex(&log_mutex, 1);
	if (string != local)
		free(string);
	if (log_sync)
		debug_flush();
	return 0;
}

#define RUNNER_LOG_RATE 50
#define RUNNER_LOG_BURST 400

static int runner_log(const char *prefix, const char *tag, const char *fmt, va_list list) {
	if (!log_enabled || !log_available() || !fmt)
		return 0;
	static char string[0x4000], last[256];
	static uint32_t repeats, last_time, tokens = RUNNER_LOG_BURST, refill_time, over_budget;
	const uint32_t token_us = 1000000 / RUNNER_LOG_RATE;
	sceKernelLockLwMutex(&android_log_mutex, 1, NULL);
	uint32_t now = sceKernelGetProcessTimeLow();
	uint32_t earned = (now - refill_time) / token_us;
	if (earned >= RUNNER_LOG_BURST - tokens) {
		tokens = RUNNER_LOG_BURST;
		refill_time = now;
	} else if (earned) {
		tokens += earned;
		refill_time += earned * token_us;
	}
	if (!tokens) {
		over_budget++;
		sceKernelUnlockLwMutex(&android_log_mutex, 1);
		return 0;
	}
	if (over_budget) {
		debugPrintf("[LOG] (%u runner lines rate-limited)\n", over_budget);
		over_budget = 0;
	}
	const char *text;
	if (fmt[0] == '%' && fmt[1] == 's' && !fmt[2]) {
		text = va_arg(list, const char *);
		if (!text)
			text = "(null)";
	} else {
		va_list copy;
		va_copy(copy, list);
		if (log_format(string, (int)sizeof(string), fmt, copy) < 0)
			vsnprintf(string, sizeof(string), fmt, list);
		va_end(copy);
		text = string;
	}
	if (!strncmp(text, last, sizeof(last) - 1) && now - last_time < 1000000) {
		repeats++;
		last_time = now;
		sceKernelUnlockLwMutex(&android_log_mutex, 1);
		return 0;
	}
	if (repeats)
		debugPrintf("[LOG] (previous message repeated %u more times)\n", repeats);
	repeats = 0;
	last_time = now;
	strncpy(last, text, sizeof(last) - 1);
	last[sizeof(last) - 1] = '\0';
	tokens--;
	int len = (int)strlen(text);
	while (len && (text[len - 1] == '\n' || text[len - 1] == '\r'))
		len--;
	if (text != string) {
		len = len < (int)sizeof(string) - 1 ? len : (int)sizeof(string) - 1;
		memcpy(string, text, (size_t)len);
	}
	string[len] = 0;
	if (tag)
		debugPrintf("%s %s: %s\n", prefix, tag, string);
	else
		debugPrintf("%s %s\n", prefix, string);
	sceKernelUnlockLwMutex(&android_log_mutex, 1);
	return 0;
}

static int __android_log_print(int prio, const char *tag, const char *fmt, ...) {
	(void)prio;
	va_list list;
	va_start(list, fmt);
	runner_log("[LOG]", tag, fmt, list);
	va_end(list);
	return 0;
}

static int __android_log_vprint(int prio, const char *tag, const char *fmt, va_list list) {
	(void)prio;
	return runner_log("[LOGV]", tag, fmt, list);
}

static int runner_printf(const char *fmt, ...) {
	va_list list;
	va_start(list, fmt);
	runner_log("[PRINTF]", NULL, fmt, list);
	va_end(list);
	return 0;
}

static int runner_yyerror(const char *fmt, ...) {
	va_list list;
	va_start(list, fmt);
	runner_log("[YYERROR]", NULL, fmt, list);
	va_end(list);
	return 0;
}

static int DebugPrintf(int *target, const char *fmt, ...) {
	(void)target;
	va_list list;
	va_start(list, fmt);
	runner_log("[DBG]", NULL, fmt, list);
	va_end(list);
	return 0;
}

int ret0(void) { return 0; }
static int ret1(void) { return 1; }

// --- Config (ux0:data/gms/karoshi/yyl.cfg) ---

static void loadConfig(const char *game) {
	char configFile[512];
	char buffer[YYL_KEY_SIZE];
	int value;
#ifdef STANDALONE_MODE
	snprintf(configFile, sizeof(configFile), "app0:yyl.cfg");
#else
	snprintf(configFile, sizeof(configFile), "%s/%s/yyl.cfg", DATA_PATH, game);
#endif
	FILE *config = fopen(configFile, "r");
	if (config) {
		while (yyl_read_setting(config, buffer, &value)) {
			if (strcmp("forceGLES1", buffer) == 0) forceGL1 = value;
			else if (strcmp("bilinear", buffer) == 0 || strcmp("forceBilinear", buffer) == 0) forceBilinear = value;
			else if (strcmp("showSplash", buffer) == 0) forceSplashSkip = !value;
			else if (strcmp("noSplash", buffer) == 0) forceSplashSkip = value;
			else if (strcmp("useAudio", buffer) == 0) disableAudio = !value;
			else if (strcmp("disableAudio", buffer) == 0) disableAudio = value;
			else if (strcmp("trophies", buffer) == 0) trophies_cfg = value;
			else if (strcmp("touch", buffer) == 0 || strcmp("touchControls", buffer) == 0) touch_enabled = value;
			else if (strcmp("debugMode", buffer) == 0) debugMode = value;
			else if (strcmp("logging", buffer) == 0) log_setting = value;
			else if (strcmp("memOverlay", buffer) == 0) mem_overlay = value;
			else if (strcmp("maximizeMem", buffer) == 0) maximizeMem = value;
			else if (strcmp("squeezeMem", buffer) == 0) squeeze_mem = value;
			else if (strcmp("uncachedMem", buffer) == 0) uncached_mem = value;
			else if (strcmp("doubleBuffering", buffer) == 0) double_buffering = value;
			else if (strcmp("platTarget", buffer) == 0 && value >= 0 && value < YYL_PLATFORM_COUNT) platTarget = value;
		}
		fclose(config);
	}
}

// --- Bionic / pthread / libc shims ---

#define MUTEX_TYPE_NORMAL     0x0000
#define MUTEX_TYPE_RECURSIVE  0x4000
#define MUTEX_TYPE_ERRORCHECK 0x8000

static void init_static_mutex(pthread_mutex_t **mutex) {
	pthread_mutex_t *old = *mutex, init;
	switch ((int)(intptr_t)old) {
	case MUTEX_TYPE_NORMAL: init = PTHREAD_MUTEX_INITIALIZER; break;
	case MUTEX_TYPE_RECURSIVE: init = PTHREAD_RECURSIVE_MUTEX_INITIALIZER; break;
	case MUTEX_TYPE_ERRORCHECK: init = PTHREAD_ERRORCHECK_MUTEX_INITIALIZER; break;
	default: return;
	}
	pthread_mutex_t *mtxMem = vglCalloc(1, sizeof(pthread_mutex_t));
	sceClibMemcpy(mtxMem, &init, sizeof(pthread_mutex_t));
	if (!__sync_bool_compare_and_swap(mutex, old, mtxMem))
		vglFree(mtxMem);
}

static void init_static_cond(pthread_cond_t **cond) {
	if (*cond == NULL) {
		pthread_cond_t initTmp = PTHREAD_COND_INITIALIZER;
		pthread_cond_t *condMem = vglCalloc(1, sizeof(pthread_cond_t));
		sceClibMemcpy(condMem, &initTmp, sizeof(pthread_cond_t));
		if (!__sync_bool_compare_and_swap(cond, NULL, condMem))
			vglFree(condMem);
	}
}

typedef struct {
	void *(*start)(void *);
	void *param;
} worker_start_t;

static void *worker_thread_start(void *arg) {
	worker_start_t w = *(worker_start_t *)arg;
	free(arg);
	sceKernelChangeThreadCpuAffinityMask(sceKernelGetThreadId(), WORKER_THREAD_CPU_MASK);
	return w.start(w.param);
}

static int pthread_attr_init_soloader(pthread_attr_t **attr) {
	*attr = vglCalloc(1, sizeof(pthread_attr_t));
	return pthread_attr_init(*attr);
}
static int pthread_attr_destroy_soloader(pthread_attr_t **attr) {
	int ret = pthread_attr_destroy(*attr);
	vglFree(*attr);
	return ret;
}
static int pthread_attr_setdetachstate_soloader(pthread_attr_t **attr, int state) {
	return pthread_attr_setdetachstate(*attr, !state);
}
static int pthread_attr_setstacksize_soloader(pthread_attr_t **attr, size_t stacksize) {
	return pthread_attr_setstacksize(*attr, stacksize);
}
static int pthread_attr_getstacksize_soloader(pthread_attr_t **attr, size_t *stacksize) {
	return pthread_attr_getstacksize(*attr, stacksize);
}
static int pthread_cond_init_soloader(pthread_cond_t **cond, const pthread_condattr_t **attr) {
	*cond = vglCalloc(1, sizeof(pthread_cond_t));
	return pthread_cond_init(*cond, attr ? *attr : NULL);
}
static int pthread_cond_destroy_soloader(pthread_cond_t **cond) {
	int ret = pthread_cond_destroy(*cond);
	vglFree(*cond);
	return ret;
}
static int pthread_cond_signal_soloader(pthread_cond_t **cond) {
	init_static_cond(cond);
	return pthread_cond_signal(*cond);
}
static int pthread_cond_broadcast_soloader(pthread_cond_t **cond) {
	init_static_cond(cond);
	return pthread_cond_broadcast(*cond);
}
static int pthread_cond_wait_soloader(pthread_cond_t **cond, pthread_mutex_t **mutex) {
	init_static_cond(cond);
	init_static_mutex(mutex);
	return pthread_cond_wait(*cond, *mutex);
}
static int pthread_cond_timedwait_soloader(pthread_cond_t **cond, pthread_mutex_t **mutex, struct timespec *abstime) {
	init_static_cond(cond);
	init_static_mutex(mutex);
	return pthread_cond_timedwait(*cond, *mutex, abstime);
}
static int pthread_create_soloader(pthread_t **thread, const pthread_attr_t **attr, void *(*start)(void *), void *param) {
	*thread = vglCalloc(1, sizeof(pthread_t));
	worker_start_t *w = malloc(sizeof(worker_start_t));
	w->start = start;
	w->param = param;
	if (attr != NULL) {
		pthread_attr_setstacksize((pthread_attr_t *)*attr, 512 * 1024);
		return pthread_create(*thread, *attr, worker_thread_start, w);
	} else {
		pthread_attr_t attrr;
		pthread_attr_init(&attrr);
		pthread_attr_setstacksize(&attrr, 512 * 1024);
		return pthread_create(*thread, &attrr, worker_thread_start, w);
	}
}
static int pthread_mutexattr_init_soloader(pthread_mutexattr_t **attr) {
	*attr = vglCalloc(1, sizeof(pthread_mutexattr_t));
	return pthread_mutexattr_init(*attr);
}
static int pthread_mutexattr_settype_soloader(pthread_mutexattr_t **attr, int type) {
	return pthread_mutexattr_settype(*attr, type);
}
static int pthread_mutexattr_destroy_soloader(pthread_mutexattr_t **attr) {
	int ret = pthread_mutexattr_destroy(*attr);
	vglFree(*attr);
	return ret;
}
static int pthread_mutex_init_soloader(pthread_mutex_t **mutex, const pthread_mutexattr_t **attr) {
	*mutex = vglCalloc(1, sizeof(pthread_mutex_t));
	return pthread_mutex_init(*mutex, attr ? *attr : NULL);
}
static int pthread_mutex_destroy_soloader(pthread_mutex_t **mutex) {
	int ret = pthread_mutex_destroy(*mutex);
	vglFree(*mutex);
	return ret;
}
static int pthread_mutex_lock_soloader(pthread_mutex_t **mutex) {
	init_static_mutex(mutex);
	return pthread_mutex_lock(*mutex);
}
static int pthread_mutex_trylock_soloader(pthread_mutex_t **mutex) {
	init_static_mutex(mutex);
	return pthread_mutex_trylock(*mutex);
}
static int pthread_mutex_unlock_soloader(pthread_mutex_t **mutex) {
	return pthread_mutex_unlock(*mutex);
}
static int pthread_join_soloader(const pthread_t *thread, void **value_ptr) {
	return pthread_join(*thread, value_ptr);
}
static int pthread_detach_soloader(const pthread_t *thread) {
	return pthread_detach(*thread);
}

// --- Missing GMS1 v10 ELF imports (Fix 4) ---

static int __swbuf_soloader(int c, FILE *fp) {
	return fputc(c, fp);
}

static void *memmem_soloader(const void *haystack, size_t hlen, const void *needle, size_t nlen) {
	if (nlen == 0)
		return (void *)haystack;
	if (!haystack || !needle || hlen < nlen)
		return NULL;
	const uint8_t *h = (const uint8_t *)haystack;
	const uint8_t *n = (const uint8_t *)needle;
	size_t last = hlen - nlen;
	for (size_t i = 0; i <= last; i++) {
		if (h[i] == n[0] && memcmp(h + i, n, nlen) == 0)
			return (void *)(h + i);
	}
	return NULL;
}

static int chmod_soloader(const char *path, mode_t mode) {
	(void)path;
	(void)mode;
	return 0;
}

static mode_t umask_soloader(mode_t mask) {
	(void)mask;
	return 0;
}

static int mkstemp_soloader(char *tmpl) {
	if (!tmpl) {
		errno = EINVAL;
		return -1;
	}
	size_t len = strlen(tmpl);
	if (len < 6 || strcmp(tmpl + len - 6, "XXXXXX") != 0) {
		errno = EINVAL;
		return -1;
	}
	static unsigned counter = 0;
	for (int attempt = 0; attempt < 100; attempt++) {
		unsigned v = (unsigned)sceKernelGetProcessTimeLow() ^ (counter++ * 2654435761u);
		snprintf(tmpl + len - 6, 7, "%06u", v % 1000000u);
		int fd = open(tmpl, O_RDWR | O_CREAT | O_EXCL, 0600);
		if (fd >= 0)
			return fd;
		if (errno != EEXIST)
			return -1;
	}
	errno = EEXIST;
	return -1;
}

// --- Standard C / Bionic / GL / stdio hooks ---

extern int mt_register_apk(FILE *f);
extern size_t mt_fread(void *buf, size_t size, size_t count, FILE *f);
extern int mt_fseek(FILE *f, long offset, int whence);
extern int mt_fseeko(FILE *f, off_t offset, int whence);
extern long mt_ftell(FILE *f);
extern off_t mt_ftello(FILE *f);
extern int mt_fgetc(FILE *f);
extern char *mt_fgets(char *str, int n, FILE *f);
extern int mt_fclose(FILE *f);

extern void *_Znaj;
extern void *_Znwj;
extern void *_ZdlPv;
extern void *_ZdaPv;
extern void *__aeabi_atexit;
extern void *__cxa_atexit;
extern void *__cxa_finalize;
extern void *__cxa_guard_acquire;
extern void *__cxa_guard_release;
extern void *__cxa_pure_virtual;
extern void *__cxa_allocate_exception;
extern void __cxa_throw(void *thrown_exception, void *tinfo, void (*dest)(void *));
extern void *__cxa_begin_cleanup;
extern void *__cxa_type_match;
extern void *__cxa_call_unexpected;
extern void *__gnu_unwind_frame;

extern const char *BIONIC_ctype_;
extern const short *BIONIC_tolower_tab_;
extern const short *BIONIC_toupper_tab_;

static FILE __sF_fake[0x100][3];

static int stat_hook(const char *pathname, void *statbuf) {
	struct stat st;
	int res = stat(pathname, &st);
	if (res == 0)
		*(uint64_t *)((uint8_t *)statbuf + 0x30) = (uint64_t)st.st_size;
	return res;
}

static int fstat_hook(int fd, void *statbuf) {
	struct stat st;
	int res = fstat(fd, &st);
	if (res == 0)
		*(uint64_t *)((uint8_t *)statbuf + 0x30) = (uint64_t)st.st_size;
	return res;
}

static int bionic_to_newlib_oflags(int flags) {
	int out = flags & 3;
	if (flags & 00100) out |= O_CREAT;
	if (flags & 00200) out |= O_EXCL;
	if (flags & 01000) out |= O_TRUNC;
	if (flags & 02000) out |= O_APPEND;
	return out;
}

static int open_soloader(const char *path, int flags, ...) {
	return open(path, bionic_to_newlib_oflags(flags), 0666);
}

#define READ_STREAM_BUFFER (256 * 1024)

static FILE *fopen_buffered(const char *file, const char *mode) {
	FILE *f = fopen(file, mode);
	if (f && mode[0] == 'r')
		setvbuf(f, NULL, _IOFBF, READ_STREAM_BUFFER);
	if (f && mode[0] == 'r' && !strchr(mode, '+') && !strcmp(file, apk_path) && mt_register_apk(f) < 0) {
		fclose(f);
		errno = ENOMEM;
		return NULL;
	}
	return f;
}

static FILE *fopen_hook(char *file, char *mode) {
	char *s = strstr(file, "/ux0:");
	if (s) {
		file = s + 1;
	} else if (!strstr(file, "ux0:") && !strstr(file, "app0:")) {
		char patched_fname[256];
		snprintf(patched_fname, sizeof(patched_fname), "%s%s", data_path_root, file);
		if (mode[0] == 'w' || mode[0] == 'a')
			recursive_mkdir(patched_fname);
		return fopen_buffered(patched_fname, mode);
	}
	if (mode[0] == 'w' || mode[0] == 'a') {
		char dir_copy[256];
		snprintf(dir_copy, sizeof(dir_copy), "%s", file);
		recursive_mkdir(dir_copy);
	}
	return fopen_buffered(file, mode);
}

static struct tm *localtime64(const int64_t *t) {
	time_t _t = (time_t)*t;
	return localtime(&_t);
}

static struct tm *gmtime64(const int64_t *t) {
	time_t _t = (time_t)*t;
	return gmtime(&_t);
}

static int clock_gettime_soloader(int clk, struct timespec *ts) {
	switch (clk) {
	case 0: // REALTIME
	case 5: // REALTIME_COARSE
		return clock_gettime(CLOCK_REALTIME, ts);
	case 1: // MONOTONIC
	case 2: // PROCESS_CPUTIME_ID
	case 3: // THREAD_CPUTIME_ID
	case 4: // MONOTONIC_RAW
	case 6: // MONOTONIC_COARSE
	case 7: { // BOOTTIME
		SceUInt64 us = sceKernelGetProcessTimeWide();
		ts->tv_sec = (time_t)(us / 1000000);
		ts->tv_nsec = (long)((us % 1000000) * 1000);
		return 0;
	}
	default:
		errno = EINVAL;
		return -1;
	}
}

static int nanosleep_hook(const struct timespec *req, struct timespec *rem) {
	(void)rem;
	const uint32_t usec = (uint32_t)(req->tv_sec * 1000000 + req->tv_nsec / 1000);
	return sceKernelDelayThreadCB(usec);
}

static int usleep_hook(useconds_t usec) {
	return sceKernelDelayThreadCB(usec);
}

static void glTexParameteriHook(GLenum target, GLenum pname, GLint param) {
	if (forceBilinear && (pname == GL_TEXTURE_MIN_FILTER || pname == GL_TEXTURE_MAG_FILTER))
		param = GL_LINEAR;
	glTexParameteri(target, pname, param);
}

static void glTexParameterfHook(GLenum target, GLenum pname, GLfloat param) {
	GLint iparam = (GLint)param;
	if (forceBilinear && (pname == GL_TEXTURE_MIN_FILTER || pname == GL_TEXTURE_MAG_FILTER))
		iparam = GL_LINEAR;
	glTexParameteri(target, pname, iparam);
}

static void *dlopen_hook(const char *filename, int flags) {
	(void)flags;
	debugPrintf("dlopen %s\n", filename ? filename : "(null)");
	if (forceGL1 && filename && strstr(filename, "v2"))
		return NULL;
	return (void *)0xDEADBEEF;
}

static void *dlsym_hook(void *handle, const char *symbol);

static void __stack_chk_fail_fake(void) {
	void *caller = __builtin_return_address(0);
	debugPrintf("Stack corruption detected (called from %p).\n", caller);
	debug_flush();
	sceKernelExitProcess(1);
}

static void abort_hook(void) {
	debugPrintf("abort called by %p\n", __builtin_return_address(0));
	karoshi_trophies_term();
	audio_player_stop();
	debug_flush();
	sceKernelExitProcess(0);
}

static void exit_hook(int status) {
	karoshi_trophies_term();
	audio_player_stop();
	debug_flush();
	exit(status);
}

static void game_end_internal(void) {
	debugPrintf("game_end() requested, shutting down cleanly\n");
	karoshi_trophies_term();
	audio_player_stop();
	debug_flush();
	sceKernelExitProcess(0);
}

static void game_end_gml(gms_rvalue_t *ret, void *self, void *other, int argc, gms_rvalue_t *args) {
	(void)ret; (void)self; (void)other; (void)argc; (void)args;
	game_end_internal();
}

static double GetPlatform(void) {
	switch (platTarget) {
	case 1: return 0.0;  // Windows
	case 2: return 14.0; // PS4
	default: return 4.0; // Android
	}
}

static void SetWorkingDirectory(void) {
	if (disableAudio && g_fNoAudio)
		*g_fNoAudio = 1;
	if (g_pWorkingDirectory && !*g_pWorkingDirectory)
		*g_pWorkingDirectory = strdup("assets/");
}

// --- Complete dynamic import table for Karoshi libyoyo.so (ZERO unresolved imports) ---

static so_default_dynlib default_dynlib[] = {
	{ "_tolower_tab_", (uintptr_t)&BIONIC_tolower_tab_ },
	{ "_toupper_tab_", (uintptr_t)&BIONIC_toupper_tab_ },
	{ "_ctype_", (uintptr_t)&BIONIC_ctype_ },
	{ "_Znaj", (uintptr_t)&_Znaj },
	{ "_Znwj", (uintptr_t)&_Znwj },
	{ "_ZdaPv", (uintptr_t)&_ZdaPv },
	{ "_ZdlPv", (uintptr_t)&_ZdlPv },
	{ "__aeabi_atexit", (uintptr_t)&__aeabi_atexit },
	{ "__android_log_print", (uintptr_t)&__android_log_print },
	{ "__android_log_vprint", (uintptr_t)&__android_log_vprint },
	{ "__cxa_allocate_exception", (uintptr_t)&__cxa_allocate_exception },
	{ "__cxa_atexit", (uintptr_t)&__cxa_atexit },
	{ "__cxa_begin_cleanup", (uintptr_t)&__cxa_begin_cleanup },
	{ "__cxa_call_unexpected", (uintptr_t)&__cxa_call_unexpected },
	{ "__cxa_finalize", (uintptr_t)&__cxa_finalize },
	{ "__cxa_guard_acquire", (uintptr_t)&__cxa_guard_acquire },
	{ "__cxa_guard_release", (uintptr_t)&__cxa_guard_release },
	{ "__cxa_pure_virtual", (uintptr_t)&__cxa_pure_virtual },
	{ "__cxa_throw", (uintptr_t)&__cxa_throw },
	{ "__cxa_type_match", (uintptr_t)&__cxa_type_match },
	{ "__errno", (uintptr_t)&__errno },
	{ "__gnu_unwind_frame", (uintptr_t)&__gnu_unwind_frame },
	{ "__gnu_Unwind_Find_exidx", (uintptr_t)&ret0 },
	{ "__sF", (uintptr_t)&__sF_fake },
	{ "__stack_chk_fail", (uintptr_t)&__stack_chk_fail_fake },
	{ "__stack_chk_guard", (uintptr_t)&__stack_chk_guard_fake },
	{ "__swbuf", (uintptr_t)&__swbuf_soloader },
	{ "abort", (uintptr_t)&abort_hook },
	{ "acos", (uintptr_t)&acos },
	{ "acosf", (uintptr_t)&acosf },
	{ "alBufferData", (uintptr_t)&alBufferData },
	{ "alDeleteBuffers", (uintptr_t)&alDeleteBuffers },
	{ "alDeleteSources", (uintptr_t)&alDeleteSources },
	{ "alDistanceModel", (uintptr_t)&alDistanceModel },
	{ "alGenBuffers", (uintptr_t)&alGenBuffers },
	{ "alGenSources", (uintptr_t)&alGenSources },
	{ "alGetBufferi", (uintptr_t)&alGetBufferi },
	{ "alGetError", (uintptr_t)&alGetError },
	{ "alGetSourcei", (uintptr_t)&alGetSourcei },
	{ "alGetSourcef", (uintptr_t)&alGetSourcef },
	{ "alIsBuffer", (uintptr_t)&alIsBuffer },
	{ "alListener3f", (uintptr_t)&alListener3f },
	{ "alListenerf", (uintptr_t)&alListenerf },
	{ "alListenerfv", (uintptr_t)&alListenerfv },
	{ "alSource3f", (uintptr_t)&alSource3f },
	{ "alSourcePause", (uintptr_t)&alSourcePause },
	{ "alSourcePlay", (uintptr_t)&alSourcePlay },
	{ "alSourceQueueBuffers", (uintptr_t)&alSourceQueueBuffers },
	{ "alSourceStop", (uintptr_t)&alSourceStop },
	{ "alSourceUnqueueBuffers", (uintptr_t)&alSourceUnqueueBuffers },
	{ "alSourcef", (uintptr_t)&alSourcef },
	{ "alSourcei", (uintptr_t)&alSourcei },
	{ "alcCloseDevice", (uintptr_t)&alcCloseDevice },
	{ "alcCreateContext", (uintptr_t)&alcCreateContext },
	{ "alcDestroyContext", (uintptr_t)&alcDestroyContext },
	{ "alcGetContextsDevice", (uintptr_t)&alcGetContextsDevice },
	{ "alcGetCurrentContext", (uintptr_t)&alcGetCurrentContext },
	{ "alcGetError", (uintptr_t)&alcGetError },
	{ "alcGetIntegerv", (uintptr_t)&alcGetIntegerv },
	{ "alcGetString", (uintptr_t)&alcGetString },
	{ "alcMakeContextCurrent", (uintptr_t)&alcMakeContextCurrent },
	{ "alcOpenDevice", (uintptr_t)&alcOpenDevice },
	{ "alcPauseCurrentDevice", (uintptr_t)&ret0 },
	{ "alcProcessContext", (uintptr_t)&alcProcessContext },
	{ "alcResumeCurrentDevice", (uintptr_t)&ret0 },
	{ "alcSuspendContext", (uintptr_t)&alcSuspendContext },
	{ "asin", (uintptr_t)&asin },
	{ "asinf", (uintptr_t)&asinf },
	{ "atan", (uintptr_t)&atan },
	{ "atan2", (uintptr_t)&atan2 },
	{ "atan2f", (uintptr_t)&atan2f },
	{ "atanf", (uintptr_t)&atanf },
	{ "atoi", (uintptr_t)&atoi },
	{ "atol", (uintptr_t)&atol },
	{ "atoll", (uintptr_t)&atoll },
	{ "bsearch", (uintptr_t)&bsearch },
	{ "calloc", (uintptr_t)&vglCalloc },
	{ "ceil", (uintptr_t)&ceil },
	{ "ceilf", (uintptr_t)&ceilf },
	{ "chmod", (uintptr_t)&chmod_soloader },
	{ "clearerr", (uintptr_t)&clearerr },
	{ "clock_gettime", (uintptr_t)&clock_gettime_soloader },
	{ "close", (uintptr_t)&close },
	{ "compress", (uintptr_t)&compress },
	{ "cos", (uintptr_t)&cos },
	{ "cosf", (uintptr_t)&cosf },
	{ "crc32", (uintptr_t)&crc32 },
	{ "deflate", (uintptr_t)&deflate },
	{ "deflateEnd", (uintptr_t)&deflateEnd },
	{ "deflateInit_", (uintptr_t)&deflateInit_ },
	{ "deflateInit2_", (uintptr_t)&deflateInit2_ },
	{ "deflateReset", (uintptr_t)&deflateReset },
	{ "dlclose", (uintptr_t)&ret0 },
	{ "dlopen", (uintptr_t)&dlopen_hook },
	{ "dlsym", (uintptr_t)&dlsym_hook },
	{ "dlerror", (uintptr_t)&ret0 },
	{ "exit", (uintptr_t)&exit_hook },
	{ "exp", (uintptr_t)&exp },
	{ "expf", (uintptr_t)&expf },
	{ "fclose", (uintptr_t)&mt_fclose },
	{ "fdopen", (uintptr_t)&fdopen },
	{ "feof", (uintptr_t)&feof },
	{ "ferror", (uintptr_t)&ferror },
	{ "fflush", (uintptr_t)&fflush },
	{ "fgetc", (uintptr_t)&mt_fgetc },
	{ "fgetpos", (uintptr_t)&fgetpos },
	{ "fgets", (uintptr_t)&mt_fgets },
	{ "floor", (uintptr_t)&floor },
	{ "floorf", (uintptr_t)&floorf },
	{ "fmod", (uintptr_t)&fmod },
	{ "fmodf", (uintptr_t)&fmodf },
	{ "fopen", (uintptr_t)&fopen_hook },
	{ "fprintf", (uintptr_t)&fprintf },
	{ "fputc", (uintptr_t)&fputc },
	{ "fputs", (uintptr_t)&fputs },
	{ "fread", (uintptr_t)&mt_fread },
	{ "free", (uintptr_t)&vglFree },
	{ "fscanf", (uintptr_t)&fscanf },
	{ "fseek", (uintptr_t)&mt_fseek },
	{ "fseeko", (uintptr_t)&mt_fseeko },
	{ "fstat", (uintptr_t)&fstat_hook },
	{ "ftell", (uintptr_t)&mt_ftell },
	{ "ftello", (uintptr_t)&mt_ftello },
	{ "fwrite", (uintptr_t)&fwrite },
	{ "getenv", (uintptr_t)&ret0 },
	{ "gettimeofday", (uintptr_t)&gettimeofday },
	{ "glAlphaFunc", (uintptr_t)&glAlphaFunc },
	{ "glBindBuffer", (uintptr_t)&glBindBuffer },
	{ "glBindFramebufferOES", (uintptr_t)&glBindFramebuffer },
	{ "glBindTexture", (uintptr_t)&glBindTexture },
	{ "glBlendFunc", (uintptr_t)&glBlendFunc },
	{ "glBufferData", (uintptr_t)&glBufferData },
	{ "glCheckFramebufferStatusOES", (uintptr_t)&glCheckFramebufferStatus },
	{ "glClear", (uintptr_t)&glClear },
	{ "glClearColor", (uintptr_t)&glClearColor },
	{ "glClearDepthf", (uintptr_t)&glClearDepthf },
	{ "glColorMask", (uintptr_t)&glColorMask },
	{ "glColorPointer", (uintptr_t)&glColorPointer },
	{ "glDeleteBuffers", (uintptr_t)&glDeleteBuffers },
	{ "glDeleteFramebuffersOES", (uintptr_t)&glDeleteFramebuffers },
	{ "glDeleteTextures", (uintptr_t)&glDeleteTextures },
	{ "glDepthFunc", (uintptr_t)&glDepthFunc },
	{ "glDepthMask", (uintptr_t)&glDepthMask },
	{ "glDepthRangef", (uintptr_t)&glDepthRangef },
	{ "glDisable", (uintptr_t)&glDisable },
	{ "glDisableClientState", (uintptr_t)&glDisableClientState },
	{ "glDrawArrays", (uintptr_t)&glDrawArrays },
	{ "glEnable", (uintptr_t)&glEnable },
	{ "glEnableClientState", (uintptr_t)&glEnableClientState },
	{ "glFlush", (uintptr_t)&glFlush },
	{ "glFogf", (uintptr_t)&glFogf },
	{ "glFogfv", (uintptr_t)&glFogfv },
	{ "glFramebufferTexture2DOES", (uintptr_t)&glFramebufferTexture2D },
	{ "glFrontFace", (uintptr_t)&glFrontFace },
	{ "glGenBuffers", (uintptr_t)&glGenBuffers },
	{ "glGenFramebuffersOES", (uintptr_t)&glGenFramebuffers },
	{ "glGenTextures", (uintptr_t)&glGenTextures },
	{ "glGetError", (uintptr_t)&glGetError },
	{ "glGetString", (uintptr_t)&glGetString },
	{ "glHint", (uintptr_t)&ret0 },
	{ "glLightModelfv", (uintptr_t)&glLightModelfv },
	{ "glLightf", (uintptr_t)&ret0 },
	{ "glLightfv", (uintptr_t)&glLightfv },
	{ "glLoadIdentity", (uintptr_t)&glLoadIdentity },
	{ "glLoadMatrixf", (uintptr_t)&glLoadMatrixf },
	{ "glMaterialfv", (uintptr_t)&glMaterialfv },
	{ "glMatrixMode", (uintptr_t)&glMatrixMode },
	{ "glMultMatrixf", (uintptr_t)&glMultMatrixf },
	{ "glNormalPointer", (uintptr_t)&ret0 },
	{ "glPixelStorei", (uintptr_t)&ret0 },
	{ "glPopMatrix", (uintptr_t)&glPopMatrix },
	{ "glPushMatrix", (uintptr_t)&glPushMatrix },
	{ "glReadPixels", (uintptr_t)&glReadPixels },
	{ "glScissor", (uintptr_t)&glScissor },
	{ "glTexCoordPointer", (uintptr_t)&glTexCoordPointer },
	{ "glTexEnvi", (uintptr_t)&glTexEnvi },
	{ "glTexImage2D", (uintptr_t)&glTexImage2D },
	{ "glTexParameterf", (uintptr_t)&glTexParameterfHook },
	{ "glTexParameteri", (uintptr_t)&glTexParameteriHook },
	{ "glVertexPointer", (uintptr_t)&glVertexPointer },
	{ "glViewport", (uintptr_t)&glViewport },
	{ "gmtime", (uintptr_t)&gmtime },
	{ "gmtime64", (uintptr_t)&gmtime64 },
	{ "inflate", (uintptr_t)&inflate },
	{ "inflateEnd", (uintptr_t)&inflateEnd },
	{ "inflateInit_", (uintptr_t)&inflateInit_ },
	{ "inflateInit2_", (uintptr_t)&inflateInit2_ },
	{ "inflateReset", (uintptr_t)&inflateReset },
	{ "localtime", (uintptr_t)&localtime },
	{ "localtime64", (uintptr_t)&localtime64 },
	{ "log", (uintptr_t)&log },
	{ "log10", (uintptr_t)&log10 },
	{ "longjmp", (uintptr_t)&longjmp },
	{ "lrand48", (uintptr_t)&lrand48 },
	{ "lrint", (uintptr_t)&lrint },
	{ "malloc", (uintptr_t)&vglMalloc },
	{ "memchr", (uintptr_t)&sceClibMemchr },
	{ "memcmp", (uintptr_t)&memcmp },
	{ "memcpy", (uintptr_t)&sceClibMemcpy },
	{ "memmem", (uintptr_t)&memmem_soloader },
	{ "memmove", (uintptr_t)&sceClibMemmove },
	{ "memset", (uintptr_t)&sceClibMemset },
	{ "mkdir", (uintptr_t)&mkdir },
	{ "mkstemp", (uintptr_t)&mkstemp_soloader },
	{ "mktime", (uintptr_t)&mktime },
	{ "modf", (uintptr_t)&modf },
	{ "modff", (uintptr_t)&modff },
	{ "nanosleep", (uintptr_t)&nanosleep_hook },
	{ "open", (uintptr_t)&open_soloader },
	{ "pow", (uintptr_t)&pow },
	{ "powf", (uintptr_t)&powf },
	{ "printf", (uintptr_t)&runner_printf },
	{ "pthread_attr_destroy", (uintptr_t)&pthread_attr_destroy_soloader },
	{ "pthread_attr_init", (uintptr_t)&pthread_attr_init_soloader },
	{ "pthread_attr_setdetachstate", (uintptr_t)&pthread_attr_setdetachstate_soloader },
	{ "pthread_attr_setstacksize", (uintptr_t)&pthread_attr_setstacksize_soloader },
	{ "pthread_attr_getstacksize", (uintptr_t)&pthread_attr_getstacksize_soloader },
	{ "pthread_cond_broadcast", (uintptr_t)&pthread_cond_broadcast_soloader },
	{ "pthread_cond_destroy", (uintptr_t)&pthread_cond_destroy_soloader },
	{ "pthread_cond_init", (uintptr_t)&pthread_cond_init_soloader },
	{ "pthread_cond_signal", (uintptr_t)&pthread_cond_signal_soloader },
	{ "pthread_cond_timedwait", (uintptr_t)&pthread_cond_timedwait_soloader },
	{ "pthread_cond_wait", (uintptr_t)&pthread_cond_wait_soloader },
	{ "pthread_create", (uintptr_t)&pthread_create_soloader },
	{ "pthread_detach", (uintptr_t)&pthread_detach_soloader },
	{ "pthread_getspecific", (uintptr_t)&pthread_getspecific },
	{ "pthread_join", (uintptr_t)&pthread_join_soloader },
	{ "pthread_key_create", (uintptr_t)&pthread_key_create },
	{ "pthread_key_delete", (uintptr_t)&pthread_key_delete },
	{ "pthread_mutex_destroy", (uintptr_t)&pthread_mutex_destroy_soloader },
	{ "pthread_mutex_init", (uintptr_t)&pthread_mutex_init_soloader },
	{ "pthread_mutex_lock", (uintptr_t)&pthread_mutex_lock_soloader },
	{ "pthread_mutex_trylock", (uintptr_t)&pthread_mutex_trylock_soloader },
	{ "pthread_mutex_unlock", (uintptr_t)&pthread_mutex_unlock_soloader },
	{ "pthread_mutexattr_destroy", (uintptr_t)&pthread_mutexattr_destroy_soloader },
	{ "pthread_mutexattr_init", (uintptr_t)&pthread_mutexattr_init_soloader },
	{ "pthread_mutexattr_settype", (uintptr_t)&pthread_mutexattr_settype_soloader },
	{ "pthread_once", (uintptr_t)&pthread_once },
	{ "pthread_self", (uintptr_t)&pthread_self },
	{ "pthread_setspecific", (uintptr_t)&pthread_setspecific },
	{ "puts", (uintptr_t)&puts },
	{ "qsort", (uintptr_t)&qsort },
	{ "raise", (uintptr_t)&ret0 },
	{ "read", (uintptr_t)&read },
	{ "realloc", (uintptr_t)&vglRealloc },
	{ "remove", (uintptr_t)&sceIoRemove },
	{ "rename", (uintptr_t)&sceIoRename },
	{ "setjmp", (uintptr_t)&setjmp },
	{ "setvbuf", (uintptr_t)&setvbuf },
	{ "sin", (uintptr_t)&sin },
	{ "sinf", (uintptr_t)&sinf },
	{ "snprintf", (uintptr_t)&snprintf },
	{ "sprintf", (uintptr_t)&sprintf },
	{ "sqrt", (uintptr_t)&sqrt },
	{ "sqrtf", (uintptr_t)&sqrtf },
	{ "srand48", (uintptr_t)&srand48 },
	{ "sscanf", (uintptr_t)&sscanf },
	{ "stat", (uintptr_t)&stat_hook },
	{ "strcasecmp", (uintptr_t)&strcasecmp },
	{ "strcat", (uintptr_t)&strcat },
	{ "strchr", (uintptr_t)&strchr },
	{ "strcmp", (uintptr_t)&strcmp },
	{ "strcpy", (uintptr_t)&strcpy },
	{ "strdup", (uintptr_t)&strdup },
	{ "strerror", (uintptr_t)&strerror },
	{ "strftime", (uintptr_t)&strftime },
	{ "strlen", (uintptr_t)&strlen },
	{ "strncasecmp", (uintptr_t)&sceClibStrncasecmp },
	{ "strncmp", (uintptr_t)&sceClibStrncmp },
	{ "strncpy", (uintptr_t)&sceClibStrncpy },
	{ "strndup", (uintptr_t)&strndup },
	{ "strrchr", (uintptr_t)&sceClibStrrchr },
	{ "strstr", (uintptr_t)&sceClibStrstr },
	{ "strtod", (uintptr_t)&strtod },
	{ "strtol", (uintptr_t)&strtol },
	{ "strtoul", (uintptr_t)&strtoul },
	{ "tan", (uintptr_t)&tan },
	{ "tanf", (uintptr_t)&tanf },
	{ "time", (uintptr_t)&time },
	{ "umask", (uintptr_t)&umask_soloader },
	{ "ungetc", (uintptr_t)&ungetc },
	{ "usleep", (uintptr_t)&usleep_hook },
	{ "vasprintf", (uintptr_t)&vasprintf },
	{ "vfprintf", (uintptr_t)&vfprintf },
	{ "vprintf", (uintptr_t)&vprintf },
	{ "vsnprintf", (uintptr_t)&vsnprintf },
	{ "vsprintf", (uintptr_t)&vsprintf },
	{ "wcslen", (uintptr_t)&wcslen },
	{ "write", (uintptr_t)&write },
	{ "zError", (uintptr_t)&zError },
};

static void *dlsym_hook(void *handle, const char *symbol) {
	(void)handle;
	for (size_t i = 0; i < sizeof(default_dynlib) / sizeof(so_default_dynlib); i++) {
		if (!strcmp(symbol, default_dynlib[i].symbol))
			return (void *)default_dynlib[i].func;
	}
	return vglGetProcAddress(symbol);
}

// --- Runner patching (GMS1 v10) ---

static void patch_runner(void) {
	// Fix 2: Do NOT hook LoadTextureFromPNG or png_get_IHDR! Karoshi's native
	// _Z18LoadTextureFromPNGP7Texture uses 4-arg _Z11ReadPNGFilePviPiS0_ and loads its 4 PNG pages directly.
	uintptr_t set_wd = so_symbol(&yoyoloader_mod, "_Z19SetWorkingDirectoryv");
	if (set_wd)
		hook_addr(set_wd, (uintptr_t)&SetWorkingDirectory);

	hook_addr(so_symbol(&yoyoloader_mod, "_ZN9DbgServer4InitEv"), (uintptr_t)&ret0);
	hook_addr(so_symbol(&yoyoloader_mod, "_ZN9DbgServerC2Eb"), (uintptr_t)&ret0);
	hook_addr(so_symbol(&yoyoloader_mod, "_ZN9DbgServerD2Ev"), (uintptr_t)&ret0);
	hook_addr(so_symbol(&yoyoloader_mod, "_ZN13MemoryManager10DumpMemoryEP7__sFILE"), (uintptr_t)&ret0);
	hook_addr(so_symbol(&yoyoloader_mod, "_ZN13MemoryManager10DumpMemoryEPvS0_"), (uintptr_t)&ret0);
	hook_addr(so_symbol(&yoyoloader_mod, "_ZN13MemoryManager10DumpMemoryEPvS0_b"), (uintptr_t)&ret0);

	hook_addr(so_symbol(&yoyoloader_mod, "_Z23YoYo_GetPlatform_DoWorkv"), (uintptr_t)&GetPlatform);
	hook_addr(so_symbol(&yoyoloader_mod, "_Z20GET_YoYo_GetPlatformP9CInstanceiP6RValue"), (uintptr_t)&GetPlatformInstance);
	hook_addr(so_symbol(&yoyoloader_mod, "_Z9F_GameEndR6RValueP9CInstanceS2_iPS_"), (uintptr_t)&game_end_gml);

	hook_addr(so_symbol(&yoyoloader_mod, "_ZN11TRelConsole6OutputEPKcz"), (uintptr_t)&DebugPrintf);
	hook_addr(so_symbol(&yoyoloader_mod, "_ZN17TErrStreamConsole6OutputEPKcz"), (uintptr_t)&DebugPrintf);
	hook_addr(so_symbol(&yoyoloader_mod, "_Z7YYErrorPKcz"), (uintptr_t)&runner_yyerror);

	// Patch libyoyo.so's Android -> GMS keycode lookup table (at 0x16c804, indexed by android_keycode - 4)
	// so Android KEYCODE_P (44, index 40) maps to GMS 80 (ord('P')) for Start -> Pause.
	uint32_t *keymap = (uint32_t *)(yoyoloader_mod.text_base + 0x16c804);
	if (yoyoloader_mod.text_size >= 0x16c804 + 106 * 4 &&
	    keymap[0] == 8 && keymap[15] == 38 && keymap[96] == 84) {
		uint32_t gms_p = 80; // ord('P')
		kuKernelCpuUnrestrictedMemcpy(&keymap[44 - 4], &gms_p, sizeof(gms_p));
		debugPrintf("Patched libyoyo.so keycode table: Android KEYCODE_P (44) -> GMS 80 ('P')\n");
	} else {
		debugPrintf("WARNING: libyoyo.so keycode table signature mismatch; Start pause key NOT patched\n");
	}
}

static void patch_runner_post_init(void) {
	g_fNoAudio = (uint8_t *)so_symbol(&yoyoloader_mod, "g_fNoAudio");
	g_pWorkingDirectory = (char **)so_symbol(&yoyoloader_mod, "g_pWorkingDirectory");
	g_TextureScale = (int *)so_symbol(&yoyoloader_mod, "g_TextureScale");

	int *dbg_csol = (int *)so_symbol(&yoyoloader_mod, "_dbg_csol");
	int *rel_csol = (int *)so_symbol(&yoyoloader_mod, "_rel_csol");
	uintptr_t vtv = so_symbol(&yoyoloader_mod, "_ZTV11TRelConsole");
	if (dbg_csol && *dbg_csol && vtv)
		kuKernelCpuUnrestrictedMemcpy((void *)(*dbg_csol + 0x0C), (void *)(vtv + 0x14), 4);
	if (rel_csol && *rel_csol && vtv)
		kuKernelCpuUnrestrictedMemcpy((void *)(*rel_csol + 0x0C), (void *)(vtv + 0x14), 4);
}

// --- Fake JavaVM / JNIEnv bridge for Karoshi's RunnerJNILib ---

static int GetEnv(void *vm, void **env, int r2) {
	(void)vm;
	(void)r2;
	*env = fake_env;
	return 0;
}

enum MethodIDs {
	UNKNOWN = 0,
	NOOP_METHOD,
	DOUBLE_VALUE,
	EXIT_APPLICATION,
	GAMEPAD_CONNECTED,
	GAMEPAD_DESCRIPTION,
	GET_UDID,
	GET_DEFAULT_FRAMEBUFFER,
	INIT,
	INPUT_STRING_ASYNC,
	IS_NETWORK_CONNECTED,
	OS_GET_INFO,
	PAUSE_MP3,
	PLAY_MP3,
	PLAYING_MP3,
	RESUME_MP3,
	SET_MP3_VOLUME,
	SHOW_MESSAGE,
	SHOW_MESSAGE_ASYNC,
	STOP_MP3,
	GET_MIN_BUFFER_SIZE,
	PLAY,
	STOP,
	RELEASE,
	WRITE
};

typedef struct {
	const char *name;
	int id;
} NameToMethodID;

static const NameToMethodID name_to_method_ids[] = {
	{ "doubleValue", DOUBLE_VALUE },
	{ "ExitApplication", EXIT_APPLICATION },
	{ "GamepadConnected", GAMEPAD_CONNECTED },
	{ "GamepadDescription", GAMEPAD_DESCRIPTION },
	{ "GetUDID", GET_UDID },
	{ "GetDefaultFrameBuffer", GET_DEFAULT_FRAMEBUFFER },
	{ "<init>", INIT },
	{ "InputStringAsync", INPUT_STRING_ASYNC },
	{ "isNetworkConnected", IS_NETWORK_CONNECTED },
	{ "OsGetInfo", OS_GET_INFO },
	{ "PauseMP3", PAUSE_MP3 },
	{ "PlayMP3", PLAY_MP3 },
	{ "PlayingMP3", PLAYING_MP3 },
	{ "ResumeMP3", RESUME_MP3 },
	{ "SetMP3Volume", SET_MP3_VOLUME },
	{ "ShowMessage", SHOW_MESSAGE },
	{ "ShowMessageAsync", SHOW_MESSAGE_ASYNC },
	{ "StopMP3", STOP_MP3 },
	{ "getMinBufferSize", GET_MIN_BUFFER_SIZE },
	{ "play", PLAY },
	{ "stop", STOP },
	{ "release", RELEASE },
	{ "write", WRITE },
	// Known Android-only RunnerJNILib methods handled as silent no-ops
	{ "OpenURL", NOOP_METHOD },
	{ "AdsSetup", NOOP_METHOD },
	{ "EnableAds", NOOP_METHOD },
	{ "DisableAds", NOOP_METHOD },
	{ "MoveAds", NOOP_METHOD },
	{ "AdsDisplayWidth", NOOP_METHOD },
	{ "AdsDisplayHeight", NOOP_METHOD },
	{ "AdsEngagementAvailable", NOOP_METHOD },
	{ "AdsEngagementLaunch", NOOP_METHOD },
	{ "AdsEngagementActive", NOOP_METHOD },
	{ "SendOFAchievement", NOOP_METHOD },
	{ "SendOFHighScore", NOOP_METHOD },
	{ "OpenOFDashboard", NOOP_METHOD },
	{ "LeaveRating", NOOP_METHOD },
	{ "RestrictOrientation", NOOP_METHOD },
	{ "powersaveEnable", NOOP_METHOD },
	{ "analyticsEvent", NOOP_METHOD },
	{ "analyticsEventExt", NOOP_METHOD },
	{ "GetAppStoreState", NOOP_METHOD },
	{ "GetPurchasesAvailableCount", NOOP_METHOD },
	{ "GetPurchaseProperty", NOOP_METHOD },
	{ "GetProductPurchased", NOOP_METHOD },
	{ "GetProductDownloaded", NOOP_METHOD },
	{ "GetDownloadedFileList", NOOP_METHOD },
	{ "EnableInAppBilling", NOOP_METHOD },
	{ "EnableServerlessInAppBilling", NOOP_METHOD },
	{ "AcquireInAppPurchase", NOOP_METHOD },
	{ "ConsumeInAppPurchase", NOOP_METHOD },
	{ "RestoreInAppPurchases", NOOP_METHOD },
	{ "FacebookInit", NOOP_METHOD },
	{ "FacebookLogin", NOOP_METHOD },
	{ "FacebookLogout", NOOP_METHOD },
	{ "FacebookLoginStatus", NOOP_METHOD },
	{ "FacebookDialog", NOOP_METHOD },
	{ "FacebookGraphRequest", NOOP_METHOD },
	{ "PocketChangeDisplayReward", NOOP_METHOD },
	{ "PocketChangeDisplayShop", NOOP_METHOD },
	{ "ShowLogin", NOOP_METHOD },
	{ "ShowQuestion", NOOP_METHOD },
	{ "ShowQuestionAsync", NOOP_METHOD },
	{ "InputString", NOOP_METHOD },
	{ "DownloadFileTo", NOOP_METHOD },
	{ "HttpGet", NOOP_METHOD },
	{ "HttpPost", NOOP_METHOD },
	{ "SetThreadPriority", NOOP_METHOD },
};

static int lookup_method_id(const char *name) {
	for (size_t i = 0; i < sizeof(name_to_method_ids) / sizeof(NameToMethodID); i++) {
		if (strcmp(name, name_to_method_ids[i].name) == 0)
			return name_to_method_ids[i].id;
	}
	return UNKNOWN;
}

static int GetMethodID(void *env, void *clazz, const char *name, const char *sig) {
	(void)env; (void)clazz;
	int id = lookup_method_id(name);
	if (id == UNKNOWN)
		debugPrintf("Unknown JNI method: %s %s\n", name ? name : "?", sig ? sig : "");
	return id;
}

static int GetStaticMethodID(void *env, void *clazz, const char *name, const char *sig) {
	(void)env; (void)clazz;
	int id = lookup_method_id(name);
	if (id == UNKNOWN)
		debugPrintf("Unknown JNI static method: %s %s\n", name ? name : "?", sig ? sig : "");
	return id;
}

static void CallStaticVoidMethodV(void *env, void *obj, int methodID, va_list args) {
	(void)env; (void)obj;
	va_list ap;
	va_copy(ap, args);
	switch (methodID) {
	case SHOW_MESSAGE: {
		const char *msg = va_arg(ap, const char *);
		debugPrintf("[MSG] %s\n", msg ? msg : "");
		break;
	}
	case INPUT_STRING_ASYNC: {
		const char *title = va_arg(ap, const char *);
		const char *init = va_arg(ap, const char *);
		int idx = va_arg(ap, int);
		init_ime_dialog(title ? title : "", init ? init : "");
		ime_index = idx;
		ime_active = 1;
		break;
	}
	case SHOW_MESSAGE_ASYNC: {
		const char *msg = va_arg(ap, const char *);
		int idx = va_arg(ap, int);
		init_msg_dialog(msg ? msg : "");
		msg_index = idx;
		msg_active = 1;
		break;
	}
	case PLAY_MP3: {
		const char *name = va_arg(ap, const char *);
		int loop = va_arg(ap, int);
		audio_player_play(name, loop);
		break;
	}
	case STOP_MP3:
		audio_player_stop();
		break;
	case PAUSE_MP3:
		audio_player_pause();
		break;
	case RESUME_MP3:
		audio_player_resume();
		break;
	case SET_MP3_VOLUME: {
		// OpenAL_MP3_SetVolume promotes float -> double for variadic CallStaticVoidMethod;
		// va_arg(ap, double) handles ARM EABI 8-byte alignment automatically.
		double vol = va_arg(ap, double);
		audio_player_set_volume((float)vol);
		break;
	}
	case EXIT_APPLICATION:
		game_end_internal();
		break;
	case NOOP_METHOD:
	case UNKNOWN:
		break;
	default:
		debugPrintf("CallStaticVoidMethodV(%d)\n", methodID);
		break;
	}
	va_end(ap);
}

static int CallStaticBooleanMethodV(void *env, void *obj, int methodID, va_list args) {
	(void)env; (void)obj;
	va_list ap;
	va_copy(ap, args);
	int r = 0;
	switch (methodID) {
	case GAMEPAD_CONNECTED:
		r = is_gamepad_connected(va_arg(ap, int));
		break;
	case PLAYING_MP3:
		r = audio_player_is_playing();
		break;
	case IS_NETWORK_CONNECTED:
	case NOOP_METHOD:
	case UNKNOWN:
		r = 0;
		break;
	default:
		debugPrintf("CallStaticBooleanMethodV(%d)\n", methodID);
		r = 0;
		break;
	}
	va_end(ap);
	return r;
}

static int CallStaticByteMethod(void *env, void *obj, int methodID, va_list args) {
	(void)env; (void)obj; (void)methodID; (void)args;
	return 0;
}

static uint64_t CallLongMethodV(void *env, void *obj, int methodID, va_list args) {
	(void)env; (void)obj; (void)methodID; (void)args;
	return 0;
}

static int FindClass(void *env, const char *name) {
	(void)env;
	if (!name)
		return 0x41414141;
	if (!strcmp(name, "java/lang/String"))
		return 1;
	if (!strcmp(name, "android/media/AudioTrack"))
		return 2;
	return 0x41414141;
}

static void *NewGlobalRef(void *env, void *obj) { (void)env; (void)obj; return (void *)0x42424242; }
static void *NewWeakGlobalRef(void *env, void *obj) { (void)env; (void)obj; return (void *)0x45454545; }
static void DeleteGlobalRef(void *env, void *obj) { (void)env; (void)obj; }
static void *NewObjectV(void *env, void *clazz, int methodID, va_list args) { (void)env; (void)clazz; (void)methodID; (void)args; return (void *)0x43434343; }
static void *GetObjectClass(void *env, void *obj) { (void)env; (void)obj; return (void *)0x44444444; }
static char *NewString(void *env, char *bytes) { (void)env; return bytes; }
static char *NewStringUTF(void *env, char *bytes) { (void)env; return bytes; }
static char *GetStringUTFChars(void *env, char *string, unsigned char *isCopy) {
	(void)env;
	if (isCopy)
		*isCopy = 0;
	return string;
}
static int GetJavaVM(void *env, void **vm) { (void)env; *vm = fake_vm; return 0; }
static int GetFieldID(void *env, void *clazz, const char *name, const char *sig) { (void)env; (void)clazz; (void)name; (void)sig; return 0; }
static int GetStaticFieldID(void *env, void *clazz, const char *name, const char *sig) {
	(void)env; (void)clazz; (void)sig;
	return (name && !strcmp("MANUFACTURER", name)) ? 1 : 0;
}
static void *GetStaticObjectField(void *env, void *clazz, int fieldID) {
	(void)env; (void)clazz;
	return fieldID == 1 ? (void *)"Sony" : NULL;
}
static int GetBooleanField(void *env, void *obj, int fieldID) { (void)env; (void)obj; (void)fieldID; return 0; }
static int GetIntField(void *env, void *obj, int fieldID) { (void)env; (void)obj; (void)fieldID; return 0; }
static void *CallObjectMethodV(void *env, void *obj, int methodID, va_list args) { (void)env; (void)obj; (void)methodID; (void)args; return NULL; }

static void *CallStaticObjectMethodV(void *env, void *obj, int methodID, va_list args) {
	(void)env; (void)obj; (void)args;
	switch (methodID) {
	case GAMEPAD_DESCRIPTION:
		return (void *)"PS Vita";
	case GET_UDID:
		return (void *)"1234";
	case NOOP_METHOD:
	case UNKNOWN:
		return NULL;
	default:
		debugPrintf("CallStaticObjectMethodV(%d)\n", methodID);
		return NULL;
	}
}

static SceUID audio_port = -1;

static int CallStaticIntMethodV(void *env, void *obj, int methodID, va_list args) {
	(void)env; (void)obj;
	va_list ap;
	va_copy(ap, args);
	int r = 0;
	switch (methodID) {
	case GET_DEFAULT_FRAMEBUFFER:
		r = 0;
		break;
	case GET_MIN_BUFFER_SIZE: {
		int rate = va_arg(ap, int);
		int ch_cfg = va_arg(ap, int);
		int channels = (ch_cfg == 0x03) ? 2 : 1;
		audio_port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_VOICE,
			4096 / (2 * channels), rate, (SceAudioOutMode)(channels - 1));
		r = 4096;
		break;
	}
	case OS_GET_INFO:
		if (Java_com_yoyogames_runner_RunnerJNILib_CreateVersionDSMap) {
			r = Java_com_yoyogames_runner_RunnerJNILib_CreateVersionDSMap(
				fake_env, 0, 7, "v1.0", "PSVita", "PSVita", "Sony Computer Entertainment",
				"armeabi", "armeabi-v7a", "YoYo Loader", "ARM Cortex A9",
				"v1.0", "Global", "v1.0", 1);
		}
		break;
	case NOOP_METHOD:
	case UNKNOWN:
		r = 0;
		break;
	default:
		debugPrintf("CallStaticIntMethodV(%d)\n", methodID);
		r = 0;
		break;
	}
	va_end(ap);
	return r;
}

static double CallStaticDoubleMethodV(void *env, void *obj, int methodID, va_list args) {
	(void)env; (void)obj; (void)methodID; (void)args;
	return 0.0;
}

static int CallBooleanMethodV(void *env, void *obj, int methodID, va_list args) {
	(void)env; (void)obj; (void)methodID; (void)args;
	return 0;
}

static double CallDoubleMethodV(void *env, void *obj, int methodID, va_list args) {
	(void)env; (void)obj; (void)args;
	if (methodID == DOUBLE_VALUE) {
		double r = jni_double;
		jni_double = 0.0;
		return r;
	}
	return 0.0;
}

static int CallNonVirtualIntMethod(void *env, void *obj, int classID, int methodID, uintptr_t *args) {
	(void)env; (void)obj; (void)classID;
	if (methodID == WRITE && audio_port >= 0) {
		sceAudioOutOutput(audio_port, (void *)args[0]);
		return (int)args[2];
	}
	return 0;
}

static void CallNonVirtualVoidMethod(void *env, void *obj, int classID, int methodID, uintptr_t *args) {
	(void)env; (void)obj; (void)classID; (void)methodID; (void)args;
}

static void CallVoidMethodV(void *env, void *obj, int methodID, va_list args) {
	(void)env; (void)obj; (void)methodID; (void)args;
}

static void *NewIntArray(void *env, int size) { (void)env; return vglMalloc(sizeof(int) * (size_t)size); }
static void *NewCharArray(void *env, int size) { (void)env; return vglMalloc((size_t)size); }
static void *NewDoubleArray(void *env, int size) { (void)env; return vglMalloc(sizeof(double) * (size_t)size); }
static void *NewObjectArray(void *env, int size, int clazz, void *elements) {
	(void)env; (void)clazz;
	void **r = vglCalloc(size ? (size_t)size : 1, sizeof(void *));
	if (elements) {
		for (int i = 0; i < size; i++)
			r[i] = elements;
	}
	return r;
}
static int GetArrayLength(void *env, void *array) { (void)env; (void)array; return 0; }
static void SetIntArrayRegion(void *env, int *array, int start, int len, int *buf) {
	(void)env;
	sceClibMemcpy(&array[start], buf, sizeof(int) * (size_t)len);
}
static void SetDoubleArrayRegion(void *env, double *array, int start, int len, double *buf) {
	(void)env;
	sceClibMemcpy(&array[start], buf, sizeof(double) * (size_t)len);
}
static void SetObjectArrayElement(void *env, void **array, int index, void *val) {
	(void)env;
	if (array)
		array[index] = val;
}
static void *GetObjectArrayElement(void *env, void **array, int index) {
	(void)env;
	return array ? array[index] : NULL;
}
static void GetByteArrayRegion(void *env, uint8_t *array, int start, int len, void *buf) {
	(void)env;
	sceClibMemcpy(buf, &array[start], (size_t)len);
}
static int PushLocalFrame(void *env, int capacity) { (void)env; (void)capacity; return 0; }
static void *PopLocalFrame(void *env, void *obj) { (void)env; (void)obj; return NULL; }
static void *GetPrimitiveArrayCritical(void *env, void *arr, unsigned char *isCopy) {
	(void)env;
	if (isCopy)
		*isCopy = 0;
	return arr;
}
static void ReleasePrimitiveArrayCritical(void *env, void *arr, void *carray, int mode) {
	(void)env; (void)arr; (void)carray; (void)mode;
}

static int check_kubridge(void) {
	int search_unk[2];
	return _vshKernelSearchModuleByName("kubridge", search_unk);
}

// --- Main Loop ---

static void main_loop(void) {
	// GMS1 v10 Process(JNIEnv*, jclass, int w, int h, float ax, float ay, float az, int keypadOpen, int orientation)
	int (*Java_com_yoyogames_runner_RunnerJNILib_Process)(
		void *env, int obj, int w, int h, float ax, float ay, float az, int keypad_open, int orientation) =
		(int (*)(void *, int, int, int, float, float, float, int, int))
		so_symbol(&yoyoloader_mod, "Java_com_yoyogames_runner_RunnerJNILib_Process");
	void (*Java_com_yoyogames_runner_RunnerJNILib_InputResult)(void *env, int obj, char *str, int state, int id) =
		(void (*)(void *, int, char *, int, int))
		so_symbol(&yoyoloader_mod, "Java_com_yoyogames_runner_RunnerJNILib_InputResult");
	g_IOFrameCount = (uint32_t *)so_symbol(&yoyoloader_mod, "g_IOFrameCount");

	int lastX[SCE_TOUCH_MAX_REPORT] = { -1, -1, -1, -1, -1, -1, -1, -1 };
	int lastY[SCE_TOUCH_MAX_REPORT] = { -1, -1, -1, -1, -1, -1, -1, -1 };

	for (;;) {
		glBindFramebuffer(GL_FRAMEBUFFER, 0);
		glViewport(0, 0, SCREEN_W, SCREEN_H);
		glScissor(0, 0, SCREEN_W, SCREEN_H);

		if (!g_IOFrameCount || *g_IOFrameCount >= 1)
			GamePadUpdate();

		if (touch_enabled && Java_com_yoyogames_runner_RunnerJNILib_TouchEvent) {
			SceTouchData touch;
			memset(&touch, 0, sizeof(touch));
			sceTouchPeek(SCE_TOUCH_PORT_FRONT, &touch, 1);
			for (int i = 0; i < SCE_TOUCH_MAX_REPORT; i++) {
				if (i < touch.reportNum) {
					float x = (float)touch.report[i].x * (float)SCREEN_W / 1920.0f;
					float y = (float)touch.report[i].y * (float)SCREEN_H / 1088.0f;
					if (lastX[i] == -1 || lastY[i] == -1)
						Java_com_yoyogames_runner_RunnerJNILib_TouchEvent(fake_env, 0, TOUCH_DOWN, i, x, y);
					else if (lastX[i] != (int)x || lastY[i] != (int)y)
						Java_com_yoyogames_runner_RunnerJNILib_TouchEvent(fake_env, 0, TOUCH_MOVE, i, x, y);
					lastX[i] = (int)x;
					lastY[i] = (int)y;
				} else if (lastX[i] != -1 || lastY[i] != -1) {
					Java_com_yoyogames_runner_RunnerJNILib_TouchEvent(fake_env, 0, TOUCH_UP, i, (float)lastX[i], (float)lastY[i]);
					lastX[i] = -1;
					lastY[i] = -1;
				}
			}
		}

		// Always pass keypadOpen = 1 to activate Karoshi's native Xperia Play / PlayStation mode
		// (hides virtual touch keys, renders the dark TV bezel, enables menu cursors, [L]+[R] restart, and Triangle).
		int running = Java_com_yoyogames_runner_RunnerJNILib_Process(
			fake_env, 0, SCREEN_W, SCREEN_H, 0.0f, 0.0f, 0.0f, 1, 0);
		if (!running)
			game_end_internal();

		if (ime_active) {
			char *r = get_ime_dialog_result();
			if (r) {
				if (Java_com_yoyogames_runner_RunnerJNILib_InputResult)
					Java_com_yoyogames_runner_RunnerJNILib_InputResult(fake_env, 0, r, 1, ime_index);
				ime_active = 0;
			}
			vglSwapBuffers(GL_TRUE);
		} else if (msg_active) {
			if (get_msg_dialog_result()) {
				if (Java_com_yoyogames_runner_RunnerJNILib_InputResult)
					Java_com_yoyogames_runner_RunnerJNILib_InputResult(fake_env, 0, "OK", 1, msg_index);
				msg_active = 0;
			}
			vglSwapBuffers(GL_TRUE);
		} else {
			vglSwapBuffers(GL_FALSE);
			screenshot_check();
			static int power_tick_frames = 0;
			boot_power_ticks = 0;
			if (++power_tick_frames >= 60) {
				power_tick_frames = 0;
				sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DEFAULT);
			}
		}
	}
}

// --- Entry Point ---

static int boot_power_tick_thread(SceSize args, void *argp) {
	(void)args; (void)argp;
	while (boot_power_ticks) {
		sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DEFAULT);
		sceKernelDelayThread(1000 * 1000);
	}
	return sceKernelExitDeleteThread(0);
}

unsigned int _oal_thread_affinity;

static void *pthread_main(void *arg) {
	(void)arg;
	sceKernelChangeThreadCpuAffinityMask(sceKernelGetThreadId(), GAME_THREAD_CPU_MASK);
	_oal_thread_affinity = WORKER_THREAD_CPU_MASK;

	char game_name[0x200];
#if defined(APP_GAME_NAME)
	strcpy(game_name, APP_GAME_NAME);
#else
	strcpy(game_name, "karoshi");
#endif

	sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, SCE_TOUCH_SAMPLING_STATE_START);
	sceCtrlSetSamplingModeExt(SCE_CTRL_MODE_ANALOG_WIDE);

	if (scePowerGetArmClockFrequency() < 444)
		scePowerSetArmClockFrequency(444);
	scePowerSetBusClockFrequency(222);
	scePowerSetGpuClockFrequency(222);
	scePowerSetGpuXbarClockFrequency(166);

	if (file_exists("app0:game.apk"))
		snprintf(apk_path, sizeof(apk_path), "app0:game.apk");
	else
		snprintf(apk_path, sizeof(apk_path), "%s/%s/game.apk", DATA_PATH, game_name);

	snprintf(data_path_root, sizeof(data_path_root), "%s/%s/", DATA_PATH, game_name);
	snprintf(data_path, sizeof(data_path), "%s/%s/assets/", DATA_PATH, game_name);
	recursive_mkdir(data_path);

	snprintf(gxp_path, sizeof(gxp_path), "ux0:data/gms/shared/gxp/%s", game_name);
	sceIoMkdir("ux0:data/gms/shared", 0777);
	sceIoMkdir("ux0:data/gms/shared/gxp", 0777);
	sceIoMkdir("ux0:data/gms/shared/glsl", 0777);
	sceIoMkdir(gxp_path, 0777);

	loadConfig(game_name);
	log_enabled = log_setting || debugMode;

	debugPrintf("=== Karoshi Vita Loader (KRSH00001) ===\n");
	debugPrintf("APK: %s | Data: %s\n", apk_path, data_path);
	debugPrintf("Config: forceGLES1=%d bilinear=%d showSplash=%d useAudio=%d trophies=%d touch=%d debug=%d\n",
		forceGL1, forceBilinear, !forceSplashSkip, !disableAudio, trophies_cfg, touch_enabled, debugMode);

	if (check_kubridge() < 0)
		fatal_error("Error: kubridge.skprx is not installed.");
	if (!file_exists("ur0:/data/libshacccg.suprx") && !file_exists("ur0:/data/external/libshacccg.suprx"))
		fatal_error("Error: libshacccg.suprx is not installed.");

	unzFile apk_file = unzOpen(apk_path);
	if (!apk_file)
		fatal_error("Error: could not find %s.\nCopy Karoshi game.apk to ux0:data/gms/karoshi/game.apk.", apk_path);

	unz_file_info file_info;
	char so_override[512];
	snprintf(so_override, sizeof(so_override), "%slibyoyo.so", data_path_root);
	size_t so_size = 0;
	uint8_t *so_buffer = NULL;
	SceIoStat so_stat;
	if (sceIoGetstat(so_override, &so_stat) >= 0 && so_stat.st_size > 0 && so_stat.st_size <= INT_MAX) {
		so_size = (size_t)so_stat.st_size;
		so_buffer = (uint8_t *)malloc(so_size);
		if (!so_buffer || read_file_range(so_override, 0, so_buffer, so_size))
			fatal_error("Error: could not read %s.", so_override);
	} else {
		if (unzLocateFile(apk_file, "lib/armeabi-v7a/libyoyo.so", NULL) != UNZ_OK ||
		    unzGetCurrentFileInfo(apk_file, &file_info, NULL, 0, NULL, 0, NULL, 0) != UNZ_OK ||
		    file_info.uncompressed_size == 0 || file_info.uncompressed_size > INT_MAX ||
		    unzOpenCurrentFile(apk_file) != UNZ_OK)
			fatal_error("Error: could not open lib/armeabi-v7a/libyoyo.so in %s.", apk_path);
		so_size = (size_t)file_info.uncompressed_size;
		so_buffer = (uint8_t *)malloc(so_size);
		if (!so_buffer)
			fatal_error("Error: not enough memory for libyoyo.so (%u bytes).", (unsigned)so_size);
		int ok = (file_info.compression_method == 0)
			? !read_file_range(apk_path, unzGetCurrentFileZStreamPos64(apk_file), so_buffer, so_size)
			: (read_runner_entry(apk_file, so_buffer, so_size) == 0);
		if (unzCloseCurrentFile(apk_file) != UNZ_OK || !ok)
			fatal_error("Error: could not read libyoyo.so from %s.", apk_path);
	}

	int res = so_mem_load(&yoyoloader_mod, so_buffer, so_size, LOAD_ADDRESS + 0x1000000);
	free(so_buffer);
	if (res < 0)
		fatal_error("Error: could not load libyoyo.so (0x%08X).", res);

	// Optional splash screen
	uint8_t *splash_buf = NULL;
	uint32_t splash_size = 0;
	if (!forceSplashSkip && unzLocateFile(apk_file, "assets/splash.png", NULL) == UNZ_OK) {
		unzGetCurrentFileInfo(apk_file, &file_info, NULL, 0, NULL, 0, NULL, 0);
		if (unzOpenCurrentFile(apk_file) == UNZ_OK) {
			splash_size = (uint32_t)file_info.uncompressed_size;
			splash_buf = (uint8_t *)malloc(splash_size);
			if (splash_buf)
				unzReadCurrentFile(apk_file, splash_buf, splash_size);
			unzCloseCurrentFile(apk_file);
		}
	}
	unzClose(apk_file);

	// Relocate, resolve, patch, and run static C++ constructors in libyoyo.so
	so_relocate(&yoyoloader_mod);
	so_resolve(&yoyoloader_mod, default_dynlib, sizeof(default_dynlib), 0);
	patch_openal();
	patch_runner();
	so_flush_caches(&yoyoloader_mod);
	so_initialize(&yoyoloader_mod);

	// Initialize vitaGL (keep Common Dialog memory pool when trophies are enabled)
	vglSetCircularPoolSize(squeeze_mem ? 3 * 1024 : 2 * 1024 * 1024);
	vglSetSemanticBindingMode(VGL_MODE_POSTPONED);
	if (debugMode && mem_overlay)
		vglSetDisplayCallback(mem_profiler);
	vglSetupGarbageCollector(127, WORKER_THREAD_CPU_MASK);
	if (squeeze_mem)
		vglSetParamBufferSize(2 * 1024 * 1024);
	if (!uncached_mem)
		vglUseCachedMem(GL_TRUE);
	if (double_buffering)
		vglUseTripleBuffering(GL_FALSE);

	int keep_cdlg = karoshi_trophies_needs_cdlg();
	if (maximizeMem && !keep_cdlg) {
		vglInitWithCustomThreshold(0, SCREEN_W, SCREEN_H, MEMORY_VITAGL_THRESHOLD_MB * 1024 * 1024, 0, 0, 0, SCE_GXM_MULTISAMPLE_NONE);
	} else {
		if (maximizeMem && keep_cdlg)
			debugPrintf("KRSH_TROPHY keeping Common Dialog pool (ignoring maximizeMem=1 while trophies=1)\n");
		vglInitExtended(0, SCREEN_W, SCREEN_H, MEMORY_VITAGL_THRESHOLD_MB * 1024 * 1024, SCE_GXM_MULTISAMPLE_NONE);
	}
	vgl_booted = 1;

	patch_runner_post_init();
	Function_Add = (void (*)(const char *, intptr_t, int, char))
		so_symbol(&yoyoloader_mod, "_Z12Function_AddPKcPFvR6RValueP9CInstanceS4_iPS1_Eib");
	if (!Function_Add)
		Function_Add = (void (*)(const char *, intptr_t, int, char))
			so_symbol(&yoyoloader_mod, "_Z12Function_AddPcPFvR6RValueP9CInstanceS3_iPS0_Eib");
	if (Function_Add)
		Function_Add("game_end", (intptr_t)game_end_gml, 0, 1);

	patch_gamepad(game_name);

	// Initialize PS Vita trophies, install live achievement hooks, and sync existing save
	karoshi_trophies_init(WORKER_THREAD_CPU_MASK);
	karoshi_trophies_install();
	karoshi_trophies_sync_save(data_path);
	karoshi_trophies_sync_save(data_path_root);

	so_flush_caches(&yoyoloader_mod);
	hooks_report();

	// Populate fake JavaVM and JNIEnv vtables
	memset(fake_vm, 'A', sizeof(fake_vm));
	*(uintptr_t *)(fake_vm + 0x00) = (uintptr_t)fake_vm;
	*(uintptr_t *)(fake_vm + 0x10) = (uintptr_t)GetEnv;
	*(uintptr_t *)(fake_vm + 0x14) = (uintptr_t)ret0;
	*(uintptr_t *)(fake_vm + 0x18) = (uintptr_t)GetEnv;

	memset(fake_env, 'A', sizeof(fake_env));
	*(uintptr_t *)(fake_env + 0x00) = (uintptr_t)fake_env;
	*(uintptr_t *)(fake_env + 0x18) = (uintptr_t)FindClass;
	*(uintptr_t *)(fake_env + 0x4C) = (uintptr_t)PushLocalFrame;
	*(uintptr_t *)(fake_env + 0x50) = (uintptr_t)PopLocalFrame;
	*(uintptr_t *)(fake_env + 0x54) = (uintptr_t)NewGlobalRef;
	*(uintptr_t *)(fake_env + 0x58) = (uintptr_t)DeleteGlobalRef;
	*(uintptr_t *)(fake_env + 0x5C) = (uintptr_t)ret0; // DeleteLocalRef
	*(uintptr_t *)(fake_env + 0x68) = (uintptr_t)ret0; // EnsureLocalCapacity
	*(uintptr_t *)(fake_env + 0x74) = (uintptr_t)NewObjectV;
	*(uintptr_t *)(fake_env + 0x7C) = (uintptr_t)GetObjectClass;
	*(uintptr_t *)(fake_env + 0x80) = (uintptr_t)ret1; // IsInstanceOf
	*(uintptr_t *)(fake_env + 0x84) = (uintptr_t)GetMethodID;
	*(uintptr_t *)(fake_env + 0x8C) = (uintptr_t)CallObjectMethodV;
	*(uintptr_t *)(fake_env + 0x98) = (uintptr_t)CallBooleanMethodV;
	*(uintptr_t *)(fake_env + 0xD4) = (uintptr_t)CallLongMethodV;
	*(uintptr_t *)(fake_env + 0xEC) = (uintptr_t)CallDoubleMethodV;
	*(uintptr_t *)(fake_env + 0xF8) = (uintptr_t)CallVoidMethodV;
	*(uintptr_t *)(fake_env + 0x140) = (uintptr_t)CallNonVirtualIntMethod;
	*(uintptr_t *)(fake_env + 0x170) = (uintptr_t)CallNonVirtualVoidMethod;
	*(uintptr_t *)(fake_env + 0x178) = (uintptr_t)GetFieldID;
	*(uintptr_t *)(fake_env + 0x17C) = (uintptr_t)GetBooleanField;
	*(uintptr_t *)(fake_env + 0x190) = (uintptr_t)GetIntField;
	*(uintptr_t *)(fake_env + 0x1C4) = (uintptr_t)GetStaticMethodID;
	*(uintptr_t *)(fake_env + 0x1CC) = (uintptr_t)CallStaticObjectMethodV;
	*(uintptr_t *)(fake_env + 0x1D8) = (uintptr_t)CallStaticBooleanMethodV;
	*(uintptr_t *)(fake_env + 0x1E4) = (uintptr_t)CallStaticByteMethod; // CallStaticByteMethodV
	*(uintptr_t *)(fake_env + 0x208) = (uintptr_t)CallStaticIntMethodV;
	*(uintptr_t *)(fake_env + 0x22C) = (uintptr_t)CallStaticDoubleMethodV;
	*(uintptr_t *)(fake_env + 0x238) = (uintptr_t)CallStaticVoidMethodV;
	*(uintptr_t *)(fake_env + 0x240) = (uintptr_t)GetStaticFieldID;
	*(uintptr_t *)(fake_env + 0x244) = (uintptr_t)GetStaticObjectField;
	*(uintptr_t *)(fake_env + 0x28C) = (uintptr_t)NewString;
	*(uintptr_t *)(fake_env + 0x29C) = (uintptr_t)NewStringUTF;
	*(uintptr_t *)(fake_env + 0x2A4) = (uintptr_t)GetStringUTFChars;
	*(uintptr_t *)(fake_env + 0x2A8) = (uintptr_t)ret0; // ReleaseStringUTFChars
	*(uintptr_t *)(fake_env + 0x2AC) = (uintptr_t)GetArrayLength;
	*(uintptr_t *)(fake_env + 0x2B0) = (uintptr_t)NewObjectArray;
	*(uintptr_t *)(fake_env + 0x2B4) = (uintptr_t)GetObjectArrayElement;
	*(uintptr_t *)(fake_env + 0x2B8) = (uintptr_t)SetObjectArrayElement;
	*(uintptr_t *)(fake_env + 0x2C0) = (uintptr_t)NewCharArray;
	*(uintptr_t *)(fake_env + 0x2CC) = (uintptr_t)NewIntArray;
	*(uintptr_t *)(fake_env + 0x2D8) = (uintptr_t)NewDoubleArray;
	*(uintptr_t *)(fake_env + 0x320) = (uintptr_t)GetByteArrayRegion;
	*(uintptr_t *)(fake_env + 0x34C) = (uintptr_t)SetIntArrayRegion;
	*(uintptr_t *)(fake_env + 0x358) = (uintptr_t)SetDoubleArrayRegion;
	*(uintptr_t *)(fake_env + 0x36C) = (uintptr_t)GetJavaVM;
	*(uintptr_t *)(fake_env + 0x378) = (uintptr_t)GetPrimitiveArrayCritical;
	*(uintptr_t *)(fake_env + 0x37C) = (uintptr_t)ReleasePrimitiveArrayCritical;
	*(uintptr_t *)(fake_env + 0x394) = (uintptr_t)NewWeakGlobalRef;

	// GMS1 v10 Startup(JNIEnv*, jclass, jstring apkPath, jstring saveDir, jstring pkgDir)
	void (*Java_com_yoyogames_runner_RunnerJNILib_Startup)(void *env, int obj, char *apk, char *save, char *pkg) =
		(void (*)(void *, int, char *, char *, char *))
		so_symbol(&yoyoloader_mod, "Java_com_yoyogames_runner_RunnerJNILib_Startup");
	Java_com_yoyogames_runner_RunnerJNILib_CreateVersionDSMap =
		(int (*)(void *, int, int, char *, char *, char *, char *, char *, char *, char *, char *, char *, char *, char *, int))
		so_symbol(&yoyoloader_mod, "Java_com_yoyogames_runner_RunnerJNILib_CreateVersionDSMap");
	Java_com_yoyogames_runner_RunnerJNILib_TouchEvent =
		(void (*)(void *, int, int, int, float, float))
		so_symbol(&yoyoloader_mod, "Java_com_yoyogames_runner_RunnerJNILib_TouchEvent");

	if (splash_buf) {
		int w = 0, h = 0;
		uint8_t *bg_data = stbi_load_from_memory(splash_buf, (int)splash_size, &w, &h, NULL, 4);
		free(splash_buf);
		if (bg_data) {
			GLuint bg_image = 0;
			glGenTextures(1, &bg_image);
			glBindTexture(GL_TEXTURE_2D, bg_image);
			glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, bg_data);
			vglFree(bg_data);
			glEnable(GL_TEXTURE_2D);
			glEnableClientState(GL_VERTEX_ARRAY);
			glEnableClientState(GL_TEXTURE_COORD_ARRAY);
			glViewport(0, 0, SCREEN_W, SCREEN_H);
			glMatrixMode(GL_PROJECTION);
			glLoadIdentity();
			glOrtho(0, SCREEN_W, SCREEN_H, 0, -1, 1);
			glMatrixMode(GL_MODELVIEW);
			glLoadIdentity();
			float splash_vertices[] = {
				0, 0, 0,
				(float)SCREEN_W, 0, 0,
				(float)SCREEN_W, (float)SCREEN_H, 0,
				0, (float)SCREEN_H, 0
			};
			float splash_texcoords[] = { 0, 0, 1, 0, 1, 1, 0, 1 };
			glVertexPointer(3, GL_FLOAT, 0, splash_vertices);
			glTexCoordPointer(2, GL_FLOAT, 0, splash_texcoords);
			glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
			glDisableClientState(GL_VERTEX_ARRAY);
			glDisableClientState(GL_TEXTURE_COORD_ARRAY);
			vglSwapBuffers(GL_FALSE);
			glDeleteTextures(1, &bg_image);
		}
	}

	char pkg_name[64];
	strcpy(pkg_name, "com.yoyogames.droidkaroshi");
	debugPrintf("Calling RunnerJNILib_Startup(apk=%s, save=%s, pkg=%s)\n", apk_path, data_path, pkg_name);
	debug_flush();
	Java_com_yoyogames_runner_RunnerJNILib_Startup(fake_env, 0, apk_path, data_path, pkg_name);
	debugPrintf("RunnerJNILib_Startup completed; entering main loop\n");
	debug_flush();

	main_loop();
	return NULL;
}

int main(int argc, char *argv[]) {
	(void)argc;
	(void)argv;
	sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DEFAULT);
	SceUID ticker = sceKernelCreateThread("boot_power_tick", boot_power_tick_thread, 0x10000100, 0x1000, 0, 0, NULL);
	if (ticker >= 0)
		sceKernelStartThread(ticker, 0, NULL);

	pthread_t t;
	pthread_attr_t attr;
	pthread_attr_init(&attr);
	pthread_attr_setstacksize(&attr, 2 * 1024 * 1024);
	pthread_create(&t, &attr, pthread_main, NULL);

	return sceKernelExitDeleteThread(0);
}
