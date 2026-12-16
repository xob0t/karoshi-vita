/*
 * hooks.c
 *
 * Hooking helpers: RX trampoline arena (with Vita3K fallback), entry_hook (supporting both
 * standard frame-pointer prologues and GCC 4.4.3 PC-relative literal loads), stub_event,
 * hook_raw, got_write, and hook conflict/failure logging.
 */

#include <vitasdk.h>
#include <kubridge.h>
#include <stdio.h>
#include <string.h>

#include "main.h"
#include "so_util.h"
#include "hooks.h"

#define RX_ARENA_ADDRESS (LOAD_ADDRESS + 0xE00000)
#define RX_ARENA_SIZE 0x10000
static uint8_t *rx_arena;
static size_t rx_arena_used;
static int rx_arena_refused;

void *rx_alloc(size_t size) {
	if (!rx_arena) {
		SceKernelAllocMemBlockKernelOpt opt;
		memset(&opt, 0, sizeof(opt));
		opt.size = sizeof(opt);
		opt.attr = 0x1;
		opt.field_C = RX_ARENA_ADDRESS;
		SceUID block = kuKernelAllocMemBlock("karoshi rx", 0x0C20D050 /* USER_RX */, RX_ARENA_SIZE, &opt);
		// Fallback for Vita3K where the fixed address may already be occupied.
		if (block < 0) {
			SceUID fixed = block;
			opt.field_C = yoyoloader_mod.patch_base - RX_ARENA_SIZE;
			block = kuKernelAllocMemBlock("karoshi rx", 0x0C20D050 /* USER_RX */, RX_ARENA_SIZE, &opt);
			if (block < 0) {
				opt.attr = 0;
				opt.field_C = 0;
				block = kuKernelAllocMemBlock("karoshi rx", 0x0C20D050 /* USER_RX */, RX_ARENA_SIZE, &opt);
			}
			if (block >= 0 && sceKernelGetMemBlockBase(block, (void **)&rx_arena) >= 0)
				debugPrintf("rx arena: fixed address taken (0x%08X), at %p instead\n", fixed, rx_arena);
		}
		if (block < 0 || sceKernelGetMemBlockBase(block, (void **)&rx_arena) < 0) {
			debugPrintf("rx arena: allocation failed (0x%08X)\n", block);
			rx_arena = NULL;
			rx_arena_refused++;
			return NULL;
		}
	}
	size = (size + 15) & ~15;
	if (rx_arena_used + size > RX_ARENA_SIZE) {
		rx_arena_refused++;
		return NULL;
	}
	void *p = rx_arena + rx_arena_used;
	rx_arena_used += size;
	return p;
}

enum { HOOK_ENTRY, HOOK_STUB, HOOK_RAW, HOOK_GOT };
static const char *const hook_kind[] = {"entry_hook", "stub_event", "hook_raw", "got_write"};
#define CODE_KIND(k) ((k) <= HOOK_RAW)

typedef struct {
	uintptr_t target, replacement, caller;
	int kind;
} hook_record;

typedef struct {
	uintptr_t target, caller;
	const char *why;
	char name[96];
} hook_failure;

#define MAX_HOOKS 128
#define MAX_FAILURES 32
#define MAX_CONFLICTS 16
static hook_record hooks[MAX_HOOKS];
static hook_failure failures[MAX_FAILURES];
static int n_hooks, n_failures, n_entry_hooks, n_stubs, hooks_unrecorded;
static int n_raw, n_got, n_conflicts;
static char conflicts[MAX_CONFLICTS][96];

static const char *runner_symbol_at(uintptr_t addr) {
	so_module *mod = &yoyoloader_mod;
	if (!addr || !mod->dynsym || !mod->dynstr)
		return NULL;
	for (int i = 0; i < mod->num_dynsym; i++) {
		Elf32_Sym *sym = &mod->dynsym[i];
		if (sym->st_value && sym->st_name && mod->text_base + sym->st_value == addr)
			return mod->dynstr + sym->st_name;
	}
	return NULL;
}

static hook_record *hook_find_kind(uintptr_t target, int code) {
	for (int i = n_hooks - 1; target && i >= 0; i--)
		if (hooks[i].target == target && !CODE_KIND(hooks[i].kind) == !code)
			return &hooks[i];
	return NULL;
}

static hook_record *hook_find(uintptr_t target) {
	return hook_find_kind(target, 1);
}

static void hook_add(uintptr_t target, uintptr_t replacement, uintptr_t caller, int kind) {
	if (n_hooks < MAX_HOOKS)
		hooks[n_hooks++] = (hook_record){target, replacement, caller, kind};
	else
		hooks_unrecorded++;
	if (kind == HOOK_STUB)
		n_stubs++;
	else if (kind == HOOK_ENTRY)
		n_entry_hooks++;
	else if (kind == HOOK_RAW)
		n_raw++;
	else if (kind == HOOK_GOT)
		n_got++;
}

static void hook_failed(uintptr_t target, uintptr_t caller, const char *why, const char *name) {
	if (n_failures >= MAX_FAILURES) {
		n_failures++;
		return;
	}
	hook_failure *f = &failures[n_failures++];
	f->target = target;
	f->caller = caller;
	f->why = why;
	if (!name)
		name = runner_symbol_at(target);
	if (name)
		snprintf(f->name, sizeof(f->name), "%s", name);
	else if (target)
		snprintf(f->name, sizeof(f->name), "0x%08X", target);
	else
		snprintf(f->name, sizeof(f->name), "(no symbol)");
}

static void log_already_hooked(const char *what, uintptr_t target, uintptr_t caller, hook_record *by) {
	const char *name = runner_symbol_at(target);
	debugPrintf("[HOOKS] %s %s (0x%08X) from 0x%08X: already hooked by %s 0x%08X from 0x%08X\n", what,
		name ? name : "?", target, caller, hook_kind[by->kind], by->replacement, by->caller);
}

static void conflict(const char *what, const char *name, uintptr_t target, uintptr_t caller, hook_record *by,
		uintptr_t found) {
	if (by)
		debugPrintf("[HOOKS] CONFLICT %s %s (0x%08X) from 0x%08X: already taken by %s 0x%08X from 0x%08X\n", what,
			name ? name : "?", target, caller, hook_kind[by->kind], by->replacement, by->caller);
	else
		debugPrintf("[HOOKS] CONFLICT %s %s (0x%08X) from 0x%08X: replaces 0x%08X, not the runner's own\n", what,
			name ? name : "?", target, caller, found);
	if (n_conflicts < MAX_CONFLICTS)
		snprintf(conflicts[n_conflicts], sizeof(conflicts[0]), "%s %s from 0x%08X", what, name ? name : "?", caller);
	n_conflicts++;
}

static int in_runner_text(uintptr_t p) {
	return p >= yoyoloader_mod.text_base && p < yoyoloader_mod.text_base + yoyoloader_mod.text_size;
}

static int hooks_reported;

void hooks_note_log(const char *line, int len) {
	if (hooks_reported || len < 4 || !memchr(line, 'N', len) || !strncmp(line, "[HOOKS]", 7))
		return;
	for (const char *p = line; (p = strstr(p, "NOT ")) != NULL; p += 4) {
		if (p[4] < 'a' || p[4] > 'z')
			continue;
		int n = len;
		while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r' || line[n - 1] == ' '))
			n--;
		if (n_failures < MAX_FAILURES) {
			hook_failure *f = &failures[n_failures];
			memset(f, 0, sizeof(*f));
			f->why = "logged";
			snprintf(f->name, sizeof(f->name), "\"%.*s\"", n < 90 ? n : 90, line);
		}
		n_failures++;
		return;
	}
}

// Replaces an ARM function at its entry with a native wrapper, returning a trampoline to the original.
// Handles:
//  - push {..., lr}; add fp, sp, #imm  (or mov fp, sp)
//  - push {..., lr}; sub sp, sp, #imm
//  - push {..., lr}; mov Rd, Rn
//  - push {..., lr}; ldr Rd, [pc, +#imm12]  (relocates the loaded literal word into tramp[4])
//  - ubfx Rd, Rn, #lsb, #width; push {..., lr}  (e.g. DoCall in GCC 4.4.3 libyoyo.so)
static void *entry_hook_install(uintptr_t entry, void *replacement, const char **why) {
	const uint32_t *w = (const uint32_t *)entry;
	if (!entry || (entry & 3)) {
		*why = !entry ? "no symbol" : "not ARM";
		return NULL;
	}
	if (w[0] == 0xe51ff004) {
		*why = "already hooked";
		return NULL;
	}

	int is_ubfx_push = ((w[0] & 0xffe00070u) == 0xe7e00050u) &&
		(((w[0] >> 12) & 0xf) != 15) && ((w[0] & 0xf) != 15) &&
		((w[1] & 0xffffc000u) == 0xe92d4000u);

	int is_pc_ldr = 0;
	if (!is_ubfx_push) {
		if ((w[0] & 0xffffc000u) != 0xe92d4000u) {
			*why = "prologue";
			return NULL;
		}

		is_pc_ldr = ((w[1] & 0xffff0000) == 0xe59f0000) && (((w[1] >> 12) & 0xf) != 15);
		int is_safe_w1 = ((w[1] & 0xfffff000) == 0xe28db000) || // add fp, sp, #imm
			(w[1] == 0xe1a0b00d) ||                            // mov fp, sp
			((w[1] & 0xfffff000) == 0xe24dd000) ||             // sub sp, sp, #imm
			(((w[1] & 0xffff0ff0) == 0xe1a00000) && ((w[1] & 0xf) != 15) && (((w[1] >> 12) & 0xf) != 15)); // mov Rd, Rn

		if (!is_pc_ldr && !is_safe_w1) {
			*why = "prologue";
			return NULL;
		}
	}

	uint32_t *tramp = rx_alloc(is_pc_ldr ? 32 : 16);
	if (!tramp) {
		*why = "rx arena full";
		return NULL;
	}

	if (is_pc_ldr) {
		uint32_t rd = (w[1] >> 12) & 0xf;
		uint32_t imm12 = w[1] & 0xfff;
		uint32_t lit = *(const uint32_t *)(entry + 4 + 8 + imm12);
		// tramp[1] is at tramp+4, PC at tramp[1] is tramp+12 (&tramp[3]);
		// tramp[4] is at tramp+16 = PC + 4.
		uint32_t code[5] = {
			w[0],
			0xe59f0004u | (rd << 12), // ldr Rd, [pc, #4] -> tramp[4]
			0xe51ff004u,              // ldr pc, [pc, #-4] -> tramp[3]
			(uint32_t)(entry + 8),
			lit,
		};
		kuKernelCpuUnrestrictedMemcpy(tramp, code, sizeof(code));
		kuKernelFlushCaches(tramp, sizeof(code));
	} else {
		uint32_t code[4] = { w[0], w[1], 0xe51ff004u, (uint32_t)(entry + 8) };
		kuKernelCpuUnrestrictedMemcpy(tramp, code, sizeof(code));
		kuKernelFlushCaches(tramp, sizeof(code));
	}

	hook_addr(entry, (uintptr_t)replacement);
	kuKernelFlushCaches((void *)entry, 8);
	return tramp;
}

void *entry_hook(uintptr_t entry, void *replacement) {
	uintptr_t caller = (uintptr_t)__builtin_return_address(0);
	const char *why = NULL;
	void *tramp = entry_hook_install(entry, replacement, &why);
	if (tramp) {
		hook_add(entry, (uintptr_t)replacement, caller, HOOK_ENTRY);
		return tramp;
	}
	hook_record *by = hook_find(entry);
	if (by) {
		why = "already hooked";
		log_already_hooked("entry_hook NOT installed on", entry, caller, by);
	}
	hook_failed(entry, caller, why, NULL);
	return NULL;
}

uintptr_t stub_event(const char *symbol) {
	static const uint32_t bx_lr = 0xe12fff1e;
	uintptr_t entry = so_symbol(&yoyoloader_mod, symbol);
	if (entry) {
		uintptr_t caller = (uintptr_t)__builtin_return_address(0);
		hook_record *by = hook_find(entry);
		if (by && by->kind != HOOK_STUB)
			log_already_hooked("stub_event disables the hook on", entry, caller, by);
		kuKernelCpuUnrestrictedMemcpy((void *)entry, &bx_lr, 4);
		kuKernelFlushCaches((void *)entry, 4);
		hook_add(entry, 0, caller, HOOK_STUB);
	}
	return entry;
}

so_hook hook_raw(uintptr_t addr, uintptr_t dst) {
	uintptr_t caller = (uintptr_t)__builtin_return_address(0);
	if (addr) {
		hook_record *by = hook_find(addr);
		if (by && by->caller != caller)
			conflict("hook_raw on", runner_symbol_at(addr), addr, caller, by, 0);
		else if (!by && !(addr & 1) && *(const uint32_t *)addr == 0xe51ff004)
			conflict("hook_raw on", runner_symbol_at(addr), addr, caller, NULL, *(const uint32_t *)(addr + 4));
		hook_add(addr, dst, caller, HOOK_RAW);
	}
	return hook_addr(addr, dst);
}

static const char *got_symbol(const uintptr_t *slot) {
	so_module *mod = &yoyoloader_mod;
	for (int i = 0; i < mod->num_relplt; i++)
		if ((uintptr_t *)(mod->text_base + mod->relplt[i].r_offset) == slot)
			return mod->dynstr + mod->dynsym[ELF32_R_SYM(mod->relplt[i].r_info)].st_name;
	return NULL;
}

uintptr_t got_write(uintptr_t *slot, uintptr_t fn) {
	uintptr_t caller = (uintptr_t)__builtin_return_address(0);
	uintptr_t prev = *slot;
	hook_record *by = hook_find_kind((uintptr_t)slot, 0);
	if (by && by->caller != caller)
		conflict("got_write on", got_symbol(slot), (uintptr_t)slot, caller, by, 0);
	else if (!by) {
		const char *name = got_symbol(slot);
		uintptr_t own = name ? so_symbol(&yoyoloader_mod, name) : 0;
		if (own && in_runner_text(own) && prev != own)
			conflict("got_write on", name, (uintptr_t)slot, caller, NULL, prev);
	}
	hook_add((uintptr_t)slot, fn, caller, HOOK_GOT);
	*slot = fn;
	return prev;
}

void hooks_report(void) {
	char list[1024];
	int len = 0;
	list[0] = 0;
	for (int i = 0; i < n_failures && i < MAX_FAILURES && len < (int)sizeof(list); i++) {
		hook_failure *f = &failures[i];
		if (f->caller)
			len += snprintf(list + len, sizeof(list) - len, "%s%s (%s, from 0x%08X)", i ? ", " : "", f->name, f->why,
				f->caller);
		else
			len += snprintf(list + len, sizeof(list) - len, "%s%s (%s)", i ? ", " : "", f->name, f->why);
	}
	hooks_reported = 1;
	debugPrintf("[HOOKS] %d entry hooks, %d stubs%s, rx arena %u of %u bytes%s; not installed: %s%s\n",
		n_entry_hooks, n_stubs, hooks_unrecorded ? " (registry full)" : "",
		(unsigned)rx_arena_used, RX_ARENA_SIZE, rx_arena_refused ? ", refused requests" : "",
		n_failures ? list : "none", n_failures > MAX_FAILURES ? ", ..." : "");
	len = 0;
	list[0] = 0;
	for (int i = 0; i < n_conflicts && i < MAX_CONFLICTS && len < (int)sizeof(list); i++)
		len += snprintf(list + len, sizeof(list) - len, "%s%s", i ? ", " : "", conflicts[i]);
	debugPrintf("[HOOKS] also %d raw hooks, %d GOT slots; conflicts: %s%s\n", n_raw,
		n_got, n_conflicts ? list : "none", n_conflicts > MAX_CONFLICTS ? ", ..." : "");
}
