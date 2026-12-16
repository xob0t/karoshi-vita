#ifndef HOOKS_H
#define HOOKS_H

#include <stdint.h>
#include <stddef.h>

// Executable memory for trampolines: 16-byte aligned, never freed. NULL once the 64 KB arena is full.
void *rx_alloc(size_t size);

// Replaces an ARM runner function at its entry with replacement and returns a trampoline to the original.
// Supports both modern ARM prologues (push {..., lr}; add fp/mov fp) and GCC 4.4.3 prologues
// (push {..., lr}; ldr Rd, [pc, #imm12]) by relocating the PC-relative literal into the trampoline.
void *entry_hook(uintptr_t entry, void *replacement);

// Makes the runner function `symbol` return at once (bx lr). Returns its address, 0 if not found.
uintptr_t stub_event(const char *symbol);

// Called by debugPrintf with each formatted log line (without its time prefix) until hooks_report.
void hooks_note_log(const char *line, int len);

// Logs the "[HOOKS]" summary lines.
void hooks_report(void);

#endif
