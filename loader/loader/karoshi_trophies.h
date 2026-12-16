#ifndef KAROSHI_TROPHIES_H
#define KAROSHI_TROPHIES_H

// yyl.cfg key `trophies` (default 1: enabled; set trophies=0 to opt out)
extern int trophies_cfg;

// Returns 1 when trophy setup needs the Vita Common Dialog memory pool.
int karoshi_trophies_needs_cdlg(void);

// Initialize NP + NP Trophy context, run setup dialog, read unlock state, start worker thread.
void karoshi_trophies_init(int cpu_mask);

// Install live achievement hooks into libyoyo.so (DoCall + Script_Perform + F_IniWriteReal).
void karoshi_trophies_install(void);

// Retroactively sync any already-unlocked achievements found in <save_dir>karoshidata.ini.
void karoshi_trophies_sync_save(const char *save_dir);

// Queue unlock for a Karoshi built-in achievement ID (3..20 -> trophy ID 1..18).
void karoshi_trophies_unlock_achievement(int ach_id);

// Cleanly stop worker thread and tear down NP Trophy resources on exit.
void karoshi_trophies_term(void);

#endif
