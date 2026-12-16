/*
 * karoshi_trophies.c
 *
 * Local PS Vita trophies for Karoshi (KRSH00001_00, 19 trophies: 1 Platinum + 18 built-in achievements).
 *
 * Trophy ID mapping (from app0:trophies.tsv):
 *   - Trophy 0:       Platinum ("Master of Karoshi", unlocked automatically by SceNpTrophy once 1..18 unlock)
 *   - Trophies 1..18: Karoshi achievements 3..20 (trophy_id = ach_id - 2)
 *
 * Live unlock & save sync hooks:
 *   1. DoCall (entry_hook): intercepts direct GML VM calls to UpdateLatestAchievement(ach_id)
 *      (called by check_achievement(ach_id) the instant global.achievement[ach_id] transitions 0 -> 1).
 *   2. Script_Perform (entry_hook): safety net for dynamic script_execute() callers.
 *   3. F_IniWriteReal (entry_hook): intercepts ini_write_real(..., "Achievement <id>", val >= 0.5)
 *      during save_data() as a safety net.
 *   4. Boot-time save sync (karoshi_trophies_sync_save): scans karoshidata.ini on boot so players
 *      carrying an existing save receive trophies for already-earned achievements.
 *
 * Set trophies=0 in ux0:data/gms/karoshi/yyl.cfg to disable trophy initialisation and unlocks.
 */

#include <ctype.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <vitasdk.h>
#include <vitaGL.h>
#include <psp2/np/common.h>

#include "main.h"
#include "hooks.h"
#include "karoshi_trophies.h"

#define KRSH_TROPHY_MAX 128
#define KRSH_ACH_MAX 32
#define KRSH_TROPHY_COMM_ID "KRSH00001_00"
#define KRSH_TROPHY_MAP_PATH "app0:trophies.tsv"
#define KRSH_TROPHY_INVALID_CTX (-1)
#define KRSH_TROPHY_INVALID_HANDLE (-1)

#define KRSH_ERR_NP_ALREADY_INITED ((int)0x80550001u)
#define KRSH_ERR_TROPHY_ALREADY_INITED ((int)0x80551602u)
#define KRSH_ERR_COMM_SIGN_VERIFY ((int)0x8055160cu)
#define KRSH_ERR_ALREADY_UNLOCKED ((int)0x8055160fu)
#define KRSH_ERR_PLATINUM_CANNOT_UNLOCK ((int)0x80551610u)
#define KRSH_ERR_TRP_VERIFY ((int)0x80551617u)

typedef struct {
	int sdkVersion;
	SceCommonDialogParam commonParam;
	int context;
	int options;
	uint8_t reserved[128];
} SceNpTrophySetupDialogParam;

typedef struct {
	int result;
	uint8_t reserved[128];
} SceNpTrophySetupDialogResult;

typedef struct {
	uint32_t unk[4];
} SceNpTrophyUnlockState;

extern int sceNpInit(const void *opt, const void *param);
extern int sceNpTerm(void);
extern int sceNpTrophyInit(void *unk);
extern int sceNpTrophyTerm(void);
extern int sceNpTrophyCreateContext(int *context, char *commId, char *commSign, uint64_t options);
extern int sceNpTrophyDestroyContext(int context);
extern int sceNpTrophySetupDialogInit(SceNpTrophySetupDialogParam *param);
extern SceCommonDialogStatus sceNpTrophySetupDialogGetStatus(void);
extern int sceNpTrophySetupDialogGetResult(SceNpTrophySetupDialogResult *result);
extern int sceNpTrophySetupDialogAbort(void);
extern int sceNpTrophySetupDialogTerm(void);
extern int sceNpTrophyCreateHandle(int *handle);
extern int sceNpTrophyDestroyHandle(int handle);
extern int sceNpTrophyAbortHandle(int handle);
extern int sceNpTrophyUnlockTrophy(int ctx, int handle, int id, int *plat_id);
extern int sceNpTrophyGetTrophyUnlockState(int ctx, int handle, SceNpTrophyUnlockState *state, uint32_t *count);

// yyl.cfg key `trophies` (default 1: enabled)
int trophies_cfg = 1;

typedef struct {
	int trophy_id;
	int ach_id;
	char grade;
	char name[96];
} krsh_trophy_entry;

static krsh_trophy_entry s_entries[KRSH_TROPHY_MAX];
static int s_entry_count = 0;
static int s_ach_to_trophy[KRSH_ACH_MAX];
static const char *s_trophy_name[KRSH_TROPHY_MAX];
static int s_non_plat_count = 0;

static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_cond = PTHREAD_COND_INITIALIZER;
static pthread_t s_worker;
static int s_worker_started = 0;
static int s_worker_cpu_mask = 0;

static int s_ctx = KRSH_TROPHY_INVALID_CTX;
static int s_inflight_handle = KRSH_TROPHY_INVALID_HANDLE;
static int s_loaded_np = 0;
static int s_loaded_trophy = 0;
static int s_np_inited = 0;
static int s_trophy_inited = 0;
static volatile int s_ready = 0;
static volatile int s_disabled = 0;
static volatile int s_stopping = 0;

static uint32_t s_unlocked_mask[4];
static uint32_t s_queued_mask[4];
static uint32_t s_ignored_mask[4];
static int s_queue[KRSH_TROPHY_MAX];
static int s_qhead = 0, s_qtail = 0, s_qcount = 0;

static inline int mask_test(const uint32_t m[4], int id) {
	return (m[id >> 5] & (1u << (id & 31))) != 0;
}

static inline void mask_set(uint32_t m[4], int id) {
	m[id >> 5] |= 1u << (id & 31);
}

static inline void mask_clear(uint32_t m[4], int id) {
	m[id >> 5] &= ~(1u << (id & 31));
}

static const char *error_hint(int code) {
	if (code == KRSH_ERR_COMM_SIGN_VERIFY || code == KRSH_ERR_TRP_VERIFY)
		return " (install NoTrpDrm under *main for retail firmware)";
	return "";
}

int karoshi_trophies_needs_cdlg(void) {
	if (!trophies_cfg)
		return 0;
	SceIoStat st;
	return sceIoGetstat(KRSH_TROPHY_MAP_PATH, &st) >= 0;
}

static int parse_comm_id(const char *str, SceNpCommunicationId *out) {
	if (!str || !out)
		return 0;
	for (int i = 0; i < 9; i++) {
		char c = str[i];
		if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')))
			return 0;
	}
	if (str[9] != '_' || str[10] < '0' || str[10] > '9' || str[11] < '0' || str[11] > '9' || str[12] != '\0')
		return 0;
	memset(out, 0, sizeof(*out));
	memcpy(out->data, str, 9);
	out->term = '\0';
	out->num = (SceUChar8)((str[10] - '0') * 10 + (str[11] - '0'));
	out->dummy = 0;
	return 1;
}

// Parse app0:trophies.tsv: "<trophy_id>\t<ach_id>\t<grade>\t<name>"
static int load_trophy_map(const char *path) {
	FILE *f = fopen(path, "r");
	if (!f)
		return 0;

	s_entry_count = 0;
	s_non_plat_count = 0;
	memset(s_trophy_name, 0, sizeof(s_trophy_name));
	for (int i = 0; i < KRSH_ACH_MAX; i++)
		s_ach_to_trophy[i] = -1;

	char line[256];
	while (fgets(line, sizeof(line), f)) {
		size_t n = strlen(line);
		while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r'))
			line[--n] = '\0';
		if (n == 0 || line[0] == '#')
			continue;

		char *t1 = strchr(line, '\t');
		if (!t1 || t1 == line)
			continue;
		*t1 = '\0';
		char *t2 = strchr(t1 + 1, '\t');
		if (!t2)
			continue;
		*t2 = '\0';
		char *t3 = strchr(t2 + 1, '\t');
		if (!t3)
			continue;
		*t3 = '\0';

		char *end1 = NULL, *end2 = NULL;
		long tid = strtol(line, &end1, 10);
		long aid = strtol(t1 + 1, &end2, 10);
		if (!end1 || *end1 != '\0' || !end2 || *end2 != '\0')
			continue; // skip header row if present
		if (tid < 0 || tid >= KRSH_TROPHY_MAX || s_entry_count >= KRSH_TROPHY_MAX)
			continue;

		krsh_trophy_entry *e = &s_entries[s_entry_count++];
		e->trophy_id = (int)tid;
		e->ach_id = (int)aid;
		e->grade = t2[1] ? t2[1] : 'B';
		snprintf(e->name, sizeof(e->name), "%s", t3 + 1);
		s_trophy_name[tid] = e->name;
		if (aid > 0 && aid < KRSH_ACH_MAX) {
			s_ach_to_trophy[aid] = (int)tid;
			s_non_plat_count++;
		}
	}
	fclose(f);
	return s_entry_count > 0 && s_non_plat_count > 0;
}

static void teardown_np_resources(void) {
	if (s_ctx != KRSH_TROPHY_INVALID_CTX) {
		sceNpTrophyDestroyContext(s_ctx);
		s_ctx = KRSH_TROPHY_INVALID_CTX;
	}
	if (s_trophy_inited) {
		sceNpTrophyTerm();
		s_trophy_inited = 0;
	}
	if (s_np_inited) {
		sceNpTerm();
		s_np_inited = 0;
	}
	if (s_loaded_trophy) {
		sceSysmoduleUnloadModule(SCE_SYSMODULE_NP_TROPHY);
		s_loaded_trophy = 0;
	}
	if (s_loaded_np) {
		sceSysmoduleUnloadModule(SCE_SYSMODULE_NP);
		s_loaded_np = 0;
	}
}

static void disable_trophies(const char *reason) {
	int first = 0;
	pthread_mutex_lock(&s_lock);
	if (!s_disabled) {
		first = 1;
		s_disabled = 1;
		s_ready = 0;
		s_qhead = s_qtail = s_qcount = 0;
		memset(s_queued_mask, 0, sizeof(s_queued_mask));
		pthread_cond_broadcast(&s_cond);
	}
	pthread_mutex_unlock(&s_lock);
	if (first)
		debugPrintf("KRSH_TROPHY disabled: %s\n", reason);
}

static int all_non_platinum_unlocked_locked(void) {
	for (int i = 0; i < s_entry_count; i++) {
		int tid = s_entries[i].trophy_id;
		if (tid > 0 && !mask_test(s_unlocked_mask, tid))
			return 0;
	}
	return 1;
}

static void *trophy_worker_main(void *arg) {
	(void)arg;
	if (s_worker_cpu_mask)
		sceKernelChangeThreadCpuAffinityMask(sceKernelGetThreadId(), s_worker_cpu_mask);

	for (;;) {
		pthread_mutex_lock(&s_lock);
		while (!s_stopping && !s_disabled && s_qcount == 0)
			pthread_cond_wait(&s_cond, &s_lock);
		if (s_stopping || s_disabled) {
			pthread_mutex_unlock(&s_lock);
			break;
		}
		int id = s_queue[s_qhead];
		s_qhead = (s_qhead + 1) % KRSH_TROPHY_MAX;
		s_qcount--;
		if (mask_test(s_unlocked_mask, id) || mask_test(s_ignored_mask, id)) {
			mask_clear(s_queued_mask, id);
			pthread_mutex_unlock(&s_lock);
			continue;
		}
		int ctx = s_ctx;
		pthread_mutex_unlock(&s_lock);

		int handle = KRSH_TROPHY_INVALID_HANDLE;
		int plat_id = -1;
		int ret = sceNpTrophyCreateHandle(&handle);
		if (ret >= 0) {
			pthread_mutex_lock(&s_lock);
			int abort_now = s_stopping || s_disabled;
			if (!abort_now)
				s_inflight_handle = handle;
			pthread_mutex_unlock(&s_lock);

			if (!abort_now) {
				ret = sceNpTrophyUnlockTrophy(ctx, handle, id, &plat_id);
				pthread_mutex_lock(&s_lock);
				s_inflight_handle = KRSH_TROPHY_INVALID_HANDLE;
				pthread_mutex_unlock(&s_lock);
			} else {
				ret = 0;
			}
			sceNpTrophyDestroyHandle(handle);
		}

		if (s_stopping || s_disabled)
			break;

		if (ret == 0 || ret == KRSH_ERR_ALREADY_UNLOCKED) {
			int all_done = 0;
			pthread_mutex_lock(&s_lock);
			mask_set(s_unlocked_mask, id);
			mask_clear(s_queued_mask, id);
			if (plat_id >= 0 && plat_id < KRSH_TROPHY_MAX)
				mask_set(s_unlocked_mask, plat_id);
			all_done = all_non_platinum_unlocked_locked();
			pthread_mutex_unlock(&s_lock);

			const char *label = s_trophy_name[id];
			debugPrintf("KRSH_TROPHY unlocked #%03d%s%s%s%s\n",
				id,
				label ? " (" : "",
				label ? label : "",
				label ? ")" : "",
				ret == KRSH_ERR_ALREADY_UNLOCKED ? " [already]" : "");

			if (plat_id >= 0 && plat_id < KRSH_TROPHY_MAX) {
				const char *plabel = s_trophy_name[plat_id];
				debugPrintf("KRSH_TROPHY unlocked PLATINUM #%03d (%s)\n",
					plat_id, plabel ? plabel : "Master of Karoshi");
			} else if (all_done && !mask_test(s_unlocked_mask, 0) && !mask_test(s_ignored_mask, 0)) {
				// SceNpTrophy normally unlocks Platinum #0 automatically via plat_id; if every
				// non-platinum trophy is already unlocked on an older pack, attempt #0 once cleanly.
				pthread_mutex_lock(&s_lock);
				if (!mask_test(s_queued_mask, 0) && s_qcount < KRSH_TROPHY_MAX) {
					mask_set(s_queued_mask, 0);
					s_queue[s_qtail] = 0;
					s_qtail = (s_qtail + 1) % KRSH_TROPHY_MAX;
					s_qcount++;
					pthread_cond_signal(&s_cond);
				}
				pthread_mutex_unlock(&s_lock);
			}
		} else if (ret == KRSH_ERR_PLATINUM_CANNOT_UNLOCK) {
			pthread_mutex_lock(&s_lock);
			mask_set(s_ignored_mask, id);
			mask_clear(s_queued_mask, id);
			pthread_mutex_unlock(&s_lock);
			debugPrintf("KRSH_TROPHY #%03d is platinum (auto-managed by SceNpTrophy)\n", id);
		} else {
			char msg[160];
			snprintf(msg, sizeof(msg), "unlock #%d failed: 0x%08X%s", id, (unsigned)ret, error_hint(ret));
			disable_trophies(msg);
			break;
		}
	}
	return NULL;
}

static void karoshi_trophies_unlock_id(int id) {
	if (!s_ready || s_disabled || s_stopping || id < 0 || id >= KRSH_TROPHY_MAX)
		return;
	pthread_mutex_lock(&s_lock);
	if (s_ready && !s_disabled && !s_stopping &&
	    !mask_test(s_unlocked_mask, id) && !mask_test(s_queued_mask, id) && !mask_test(s_ignored_mask, id) &&
	    s_qcount < KRSH_TROPHY_MAX) {
		mask_set(s_queued_mask, id);
		s_queue[s_qtail] = id;
		s_qtail = (s_qtail + 1) % KRSH_TROPHY_MAX;
		s_qcount++;
		pthread_cond_signal(&s_cond);
	}
	pthread_mutex_unlock(&s_lock);
}

void karoshi_trophies_unlock_achievement(int ach_id) {
	if (!s_ready || s_disabled || ach_id <= 0 || ach_id >= KRSH_ACH_MAX)
		return;
	int tid = s_ach_to_trophy[ach_id];
	if (tid > 0)
		karoshi_trophies_unlock_id(tid);
}

void karoshi_trophies_init(int cpu_mask) {
	s_worker_cpu_mask = cpu_mask;
	if (!trophies_cfg) {
		disable_trophies("trophies=0");
		return;
	}
	SceIoStat st;
	if (sceIoGetstat(KRSH_TROPHY_MAP_PATH, &st) < 0) {
		disable_trophies("missing " KRSH_TROPHY_MAP_PATH);
		return;
	}
	if (!load_trophy_map(KRSH_TROPHY_MAP_PATH)) {
		disable_trophies("invalid " KRSH_TROPHY_MAP_PATH);
		return;
	}

	SceNpCommunicationId comm_id;
	if (!parse_comm_id(KRSH_TROPHY_COMM_ID, &comm_id)) {
		disable_trophies("invalid np_comm_id");
		return;
	}

	int ret;
	if (sceSysmoduleIsLoaded(SCE_SYSMODULE_NP) != SCE_SYSMODULE_LOADED) {
		ret = sceSysmoduleLoadModule(SCE_SYSMODULE_NP);
		if (ret < 0) {
			char msg[96];
			snprintf(msg, sizeof(msg), "load SCE_SYSMODULE_NP failed: 0x%08X", (unsigned)ret);
			disable_trophies(msg);
			return;
		}
		s_loaded_np = 1;
	}
	if (sceSysmoduleIsLoaded(SCE_SYSMODULE_NP_TROPHY) != SCE_SYSMODULE_LOADED) {
		ret = sceSysmoduleLoadModule(SCE_SYSMODULE_NP_TROPHY);
		if (ret < 0) {
			teardown_np_resources();
			char msg[96];
			snprintf(msg, sizeof(msg), "load SCE_SYSMODULE_NP_TROPHY failed: 0x%08X", (unsigned)ret);
			disable_trophies(msg);
			return;
		}
		s_loaded_trophy = 1;
	}

	ret = sceNpInit(NULL, NULL);
	if (ret == 0) {
		s_np_inited = 1;
	} else if (ret != KRSH_ERR_NP_ALREADY_INITED) {
		teardown_np_resources();
		char msg[128];
		snprintf(msg, sizeof(msg), "sceNpInit failed: 0x%08X", (unsigned)ret);
		disable_trophies(msg);
		return;
	}

	ret = sceNpTrophyInit(NULL);
	if (ret == 0) {
		s_trophy_inited = 1;
	} else if (ret != KRSH_ERR_TROPHY_ALREADY_INITED) {
		teardown_np_resources();
		char msg[128];
		snprintf(msg, sizeof(msg), "sceNpTrophyInit failed: 0x%08X", (unsigned)ret);
		disable_trophies(msg);
		return;
	}

	uint8_t zero_sig[160];
	memset(zero_sig, 0, sizeof(zero_sig));
	ret = sceNpTrophyCreateContext(&s_ctx, (char *)&comm_id, (char *)zero_sig, 0);
	if (ret < 0) {
		s_ctx = KRSH_TROPHY_INVALID_CTX;
		teardown_np_resources();
		char msg[160];
		snprintf(msg, sizeof(msg), "create context failed: 0x%08X%s", (unsigned)ret, error_hint(ret));
		disable_trophies(msg);
		return;
	}

	SceNpTrophySetupDialogParam setup_param;
	memset(&setup_param, 0, sizeof(setup_param));
	_sceCommonDialogSetMagicNumber(&setup_param.commonParam);
	setup_param.sdkVersion = PSP2_SDK_VERSION;
	setup_param.context = s_ctx;
	setup_param.options = 0;

	ret = sceNpTrophySetupDialogInit(&setup_param);
	if (ret < 0) {
		teardown_np_resources();
		char msg[160];
		snprintf(msg, sizeof(msg), "setup dialog init failed: 0x%08X%s", (unsigned)ret, error_hint(ret));
		disable_trophies(msg);
		return;
	}

	debugPrintf("KRSH_TROPHY setup started (%s, %d entries, %d achievements mapped)\n",
		KRSH_TROPHY_COMM_ID, s_entry_count, s_non_plat_count);
	while (sceNpTrophySetupDialogGetStatus() == SCE_COMMON_DIALOG_STATUS_RUNNING) {
		glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT);
		vglSwapBuffers(GL_TRUE);
	}

	SceNpTrophySetupDialogResult result;
	memset(&result, 0, sizeof(result));
	int res_ret = sceNpTrophySetupDialogGetResult(&result);
	int term_ret = sceNpTrophySetupDialogTerm();
	// Restore controller & touch sampling modes after SceCommonDialog closes
	sceCtrlSetSamplingModeExt(SCE_CTRL_MODE_ANALOG_WIDE);
	sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, SCE_TOUCH_SAMPLING_STATE_START);
	if (res_ret < 0 || term_ret < 0 || result.result != SCE_COMMON_DIALOG_RESULT_OK) {
		int code = res_ret < 0 ? res_ret : (result.result < 0 ? result.result : term_ret);
		teardown_np_resources();
		char msg[160];
		snprintf(msg, sizeof(msg), "setup failed: 0x%08X%s", (unsigned)code, error_hint(code));
		disable_trophies(msg);
		return;
	}

	memset(s_unlocked_mask, 0, sizeof(s_unlocked_mask));
	memset(s_queued_mask, 0, sizeof(s_queued_mask));
	memset(s_ignored_mask, 0, sizeof(s_ignored_mask));
	int handle = KRSH_TROPHY_INVALID_HANDLE;
	ret = sceNpTrophyCreateHandle(&handle);
	if (ret >= 0) {
		SceNpTrophyUnlockState state;
		memset(&state, 0, sizeof(state));
		uint32_t dummy = 0;
		ret = sceNpTrophyGetTrophyUnlockState(s_ctx, handle, &state, &dummy);
		sceNpTrophyDestroyHandle(handle);
		if (ret >= 0)
			memcpy(s_unlocked_mask, state.unk, sizeof(s_unlocked_mask));
	}
	if (ret < 0) {
		teardown_np_resources();
		char msg[160];
		snprintf(msg, sizeof(msg), "mask read failed: 0x%08X%s", (unsigned)ret, error_hint(ret));
		disable_trophies(msg);
		return;
	}

	int seeded = 0;
	for (int id = 0; id < KRSH_TROPHY_MAX; id++)
		if (mask_test(s_unlocked_mask, id))
			seeded++;

	s_ready = 1;
	if (pthread_create(&s_worker, NULL, trophy_worker_main, NULL) != 0) {
		s_ready = 0;
		teardown_np_resources();
		disable_trophies("worker thread creation failed");
		return;
	}
	s_worker_started = 1;
	debugPrintf("KRSH_TROPHY ready (%s, %d/%d already unlocked)\n",
		KRSH_TROPHY_COMM_ID, seeded, s_entry_count);
}

void karoshi_trophies_term(void) {
	pthread_mutex_lock(&s_lock);
	s_stopping = 1;
	s_ready = 0;
	int inflight = s_inflight_handle;
	if (inflight != KRSH_TROPHY_INVALID_HANDLE)
		sceNpTrophyAbortHandle(inflight);
	pthread_cond_broadcast(&s_cond);
	pthread_mutex_unlock(&s_lock);

	if (s_worker_started) {
		pthread_join(s_worker, NULL);
		s_worker_started = 0;
	}
	teardown_np_resources();
}

// ---------------------------------------------------------------- Live hooks & save sync

typedef uint8_t *(*do_call_fn)(uint32_t instr, uint8_t *stack, const uint8_t *pCode, void *vm_exec);
typedef int (*script_perform_fn)(int script_idx, void *self, void *other, int argc_m1,
	gms_rvalue_t *result, gms_rvalue_array_t *args);
typedef void (*ini_write_real_fn)(gms_rvalue_t *ret, void *self, void *other, int argc, gms_rvalue_t *args);
typedef int (*script_find_fn)(const char *name);

static do_call_fn orig_do_call = NULL;
static script_perform_fn orig_script_perform = NULL;
static ini_write_real_fn orig_ini_write_real = NULL;
static script_find_fn fn_script_find = NULL;
static int s_script_update_ach = -1;
static int s_update_ach_func_id = -1;

static int resolve_update_ach_script(void) {
	if (s_script_update_ach >= 0)
		return s_script_update_ach;
	if (fn_script_find) {
		int idx = fn_script_find("UpdateLatestAchievement");
		if (idx >= 0) {
			s_script_update_ach = idx;
			s_update_ach_func_id = 100000 + idx;
			return idx;
		}
	}
	return 54; // Verified SCRIPT[54] UpdateLatestAchievement in Karoshi v1.2.9 game.droid
}

static uint8_t *hook_do_call(uint32_t instr, uint8_t *stack, const uint8_t *pCode, void *vm_exec) {
	// GMS1 v10 VM OP_CALL executes direct script calls inline in DoCall with func_id = 100000 + script_idx.
	// Fast path: single integer comparison against cached UpdateLatestAchievement func_id.
	if (pCode && ((instr >> 16) & 0xfu) == 2u) {
		int target_id = s_update_ach_func_id;
		if (__builtin_expect(target_id < 0, 0))
			target_id = 100000 + resolve_update_ach_script();
		int func_id;
		memcpy(&func_id, pCode, sizeof(func_id));
		if (__builtin_expect(func_id == target_id, 0)) {
			uint32_t argc = instr & 0xffffu;
			if (s_ready && !s_disabled && argc >= 1 && stack) {
				const gms_rvalue_t *argv = (const gms_rvalue_t *)stack;
				if (argv[0].kind == GMS_VALUE_REAL) {
					int ach_id = (int)(argv[0].val + 0.5);
					if (ach_id >= 3 && ach_id <= 20)
						karoshi_trophies_unlock_achievement(ach_id);
				}
			}
		}
	}
	return orig_do_call(instr, stack, pCode, vm_exec);
}

static int hook_script_perform(int script_idx, void *self, void *other, int argc_m1,
		gms_rvalue_t *result, gms_rvalue_array_t *args) {
	// Safety net for dynamic script_execute() callers of UpdateLatestAchievement(id).
	// In GMS1 v10, argc_m1 is (num_args - 1), so a 1-arg call has argc_m1 == 0.
	if (s_ready && !s_disabled && argc_m1 >= 0 && args && args->data &&
	    script_idx == resolve_update_ach_script() && args->data[0].kind == GMS_VALUE_REAL) {
		int ach_id = (int)(args->data[0].val + 0.5);
		if (ach_id >= 3 && ach_id <= 20)
			karoshi_trophies_unlock_achievement(ach_id);
	}
	return orig_script_perform(script_idx, self, other, argc_m1, result, args);
}

static void hook_ini_write_real(gms_rvalue_t *ret, void *self, void *other, int argc, gms_rvalue_t *args) {
	if (s_ready && !s_disabled && argc == 3 && args &&
	    args[1].kind == GMS_VALUE_STRING && args[1].str &&
	    args[2].kind == GMS_VALUE_REAL && args[2].val >= 0.5) {
		if (strncmp(args[1].str, "Achievement ", 12) == 0) {
			int ach_id = atoi(args[1].str + 12);
			if (ach_id >= 3 && ach_id <= 20)
				karoshi_trophies_unlock_achievement(ach_id);
		}
	}
	orig_ini_write_real(ret, self, other, argc, args);
}

void karoshi_trophies_install(void) {
	if (!s_ready || s_disabled)
		return;

	fn_script_find = (script_find_fn)so_symbol(&yoyoloader_mod, "_Z11Script_FindPc");

	uintptr_t dc_addr = so_symbol(&yoyoloader_mod, "_Z6DoCalljPhPKhP6VMExec");
	if (dc_addr)
		orig_do_call = (do_call_fn)entry_hook(dc_addr, (void *)hook_do_call);

	uintptr_t sp_addr = so_symbol(&yoyoloader_mod, "_Z14Script_PerformiP9CInstanceS0_iP6RValueP20DynamicArrayOfRValue");
	if (sp_addr)
		orig_script_perform = (script_perform_fn)entry_hook(sp_addr, (void *)hook_script_perform);

	uintptr_t ini_addr = so_symbol(&yoyoloader_mod, "_Z14F_IniWriteRealR6RValueP9CInstanceS2_iPS_");
	if (ini_addr)
		orig_ini_write_real = (ini_write_real_fn)entry_hook(ini_addr, (void *)hook_ini_write_real);

	debugPrintf("KRSH_TROPHY hooks: DoCall=%d Script_Perform=%d F_IniWriteReal=%d\n",
		orig_do_call != NULL, orig_script_perform != NULL, orig_ini_write_real != NULL);
}

static void scan_ini_file(const char *path) {
	FILE *f = fopen(path, "r");
	if (!f)
		return;

	char line[256];
	int synced = 0;
	while (fgets(line, sizeof(line), f)) {
		char *p = line;
		while (*p && isspace((unsigned char)*p))
			p++;
		if (strncmp(p, "Achievement ", 12) != 0)
			continue;
		char *eq = strchr(p + 12, '=');
		if (!eq)
			continue;
		int ach_id = atoi(p + 12);
		char *val_p = eq + 1;
		while (*val_p && (isspace((unsigned char)*val_p) || *val_p == '"'))
			val_p++;
		double val = strtod(val_p, NULL);
		if (ach_id >= 3 && ach_id <= 20 && val >= 0.5) {
			karoshi_trophies_unlock_achievement(ach_id);
			synced++;
		}
	}
	fclose(f);
	if (synced)
		debugPrintf("KRSH_TROPHY save sync: queued check for %d unlocked achievement(s) from %s\n", synced, path);
}

void karoshi_trophies_sync_save(const char *save_dir) {
	if (!s_ready || s_disabled || !save_dir)
		return;
	char path[320];
	snprintf(path, sizeof(path), "%skaroshidata.ini", save_dir);
	scan_ini_file(path);
}
