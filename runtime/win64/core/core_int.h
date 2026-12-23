/* Internal declarations shared by runtime/win64/core/*.c (not for other modules: use rt64.h). */
#pragma once
#include "../rt64.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <pthread.h>

#define RT64_PRIO_CORE 15
#define RT64_PRIO_OWNER 25      /* the core owns these even when the kernel32 module also has them (TEB-based state) */       /* core implementations of kernel32 functions: a real k32 module (PRIO_REAL) replaces them */

/* Guest-visible Windows paths (the kernel32 file module maps them to host folders):
 *   C:\Program Files (x86)\Steam\steamapps\common\Marvel's Spider-Man Remastered\... -> the game folder
 *   C:\Users\Player\...          -> <save>/user/...  (Documents, AppData, Saved Games) */
/* Where the game believes it is installed: the Steam path, the same one k32_file.c
 * maps to the game folder (k32_win_game_dir). Both must agree, or the game's own
 * data paths (built from GetModuleFileName) land outside the game folder. */
#define RT64_GUEST_GAME_DIR   "C:\\Program Files (x86)\\Steam\\steamapps\\common\\Marvel's Spider-Man Remastered"
#define RT64_GUEST_EXE_PATH   RT64_GUEST_GAME_DIR "\\Spider-Man.exe"

extern const char *rt64_game_dir;          /* host folder of the game */

/* dispatch.c */
void rt64_shims_init(void);                /* registers the core and stub tables */
uint64_t rt64_proc_address_any(const char *name);
void rt64_enter(uint64_t va);              /* function-entry trace (host test builds) */
void rt64_dump_trace(void);

/* threads.c */
void rt64_process_init(void);              /* PEB, process parameters */
extern uint32_t rt64_ncpu;

/* virt.c */
void rt64_virt_register(void *base, size_t size, uint32_t protect, int image);

/* modules.c */
const char *rt64_module_name(uint64_t h);  /* NULL if not a module handle */

/* small UTF-16 helpers */
size_t rt64_wlen(const WCHAR *w);
void rt64_w2a(const WCHAR *w, char *out, size_t n);       /* UTF-16 -> UTF-8 */
size_t rt64_a2w(const char *s, WCHAR *out, size_t n);     /* UTF-8 -> UTF-16, returns chars written (no NUL) */
