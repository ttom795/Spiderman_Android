/* rt64.h: interface of the 64-bit runtime core (runtime/win64/core/).
 *
 * The core loads Spider-Man.exe at its preferred base (0x140000000), builds
 * the Windows process/thread environment (PEB, TEB, TLS, stacks), owns all
 * guest memory (heaps and VirtualAlloc, from runtime mmap, never host malloc:
 * Android may tag malloc pointers), and runs lifted code (tools/lift64).
 *
 * Other parts of the runtime (kernel32 files/threads/sync/time, DLL ports,
 * graphics, audio, input) talk to the core only through this header and
 * win64_shim.h.
 *
 * ---- How a shim is called ----
 * Lifted code calls imports through the IAT: `call [IAT]` pushes the return
 * address and calls rt_call(c, M64(IAT)). The loader filled every IAT slot with
 * a thunk address (rt64_thunk_of) that rt_call recognises. The core then calls
 * the shim as a plain C function with the Win32 prototype:
 *     result = fn(rcx, rdx, r8, r9, [rsp+0x28], [rsp+0x30], ...)   (up to 14 args)
 * where rsp is the guest stack pointer on entry (it points at the return
 * address; 0x20 bytes of shadow space follow it). The 64-bit result goes to
 * rax, and the core pops the return address.
 *   - Integer and pointer arguments and results only. A shim that takes float
 *     arguments (xmm0-3 in their positional slot) or returns float/double must
 *     be registered with rt64_register_shims_ex and a W64_FLOAT_* flag (none is
 *     needed for the startup path so far).
 *   - Results narrower than 64 bits: the game reads eax/ax/al as Windows
 *     callers do; the upper bits are not defined (as on Windows).
 *   - Shims run on the host stack of the calling thread and may call back into
 *     guest code with rt64_call_guest (window procedures, callbacks, threads).
 *
 * ---- Registering shims ----
 * A source file with shims exports a table terminated by {NULL, NULL, NULL}
 * and registers it from a constructor:
 *     static void __attribute__((constructor)) reg(void) { rt64_register_shims(w64_k32_file_shims, RT64_PRIO_REAL); }
 * Lookup is by "dll!name" (dll case-insensitive, ".dll" optional) and by name
 * alone for GetProcAddress on api-set names; the highest priority wins, so
 * real implementations (RT64_PRIO_REAL) replace the core's development
 * fallbacks (RT64_PRIO_FALLBACK, core/devstubs.c) as they land.
 */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include "win64_shim.h"
#include "../../tools/lift64/x64.h"     /* CPU, Xmm, rt_call/rt_trap/rt_cpuid/rt_rdtsc */

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ image */
#define RT64_IMAGE_BASE 0x140000000ull
typedef struct {
    uint64_t base, size;        /* where the image is mapped (identity: guest == host) */
    uint64_t entry;             /* PE entry point VA */
    uint64_t tls_start, tls_end, tls_index_va, tls_zero_fill;   /* IMAGE_TLS_DIRECTORY64 */
    uint64_t tls_callbacks_va;  /* 0-terminated array of VAs, or 0 */
    uint32_t text_rva, text_size;
    const char *path;           /* host path of Spider-Man.exe */
} RtImage;
extern RtImage rt64_image;
/* Map the exe (relocating if the preferred base is taken) and resolve its imports. 0 on success. */
int rt64_load_image(const char *exe_path);
int rt64_in_image(uint64_t va);

/* ------------------------------------------------------------------ shims */
#define RT64_PRIO_FALLBACK 0    /* core/devstubs.c: minimal behaviour so the host run progresses */
#define RT64_PRIO_STUB     10   /* stub_*.c tables (STUB-SUCCEED / STUB-FAIL) */
#define RT64_PRIO_REAL     20   /* real implementations */
#define W64_FLOAT_RET      1u   /* returns float/double in xmm0 */
#define W64_FLOAT_ARGS     2u   /* takes float args: the shim gets (CPU *c) instead and reads c->r / c->xmm itself */
void rt64_register_shims(const W64Shim *table, int prio);
void rt64_register_shims_ex(const W64Shim *table, int prio, unsigned flags);
/* Thunk VA for "dll!name" (creates an unresolved-trap thunk if nothing implements it). */
uint64_t rt64_thunk_of(const char *dll, const char *name);
/* GetProcAddress semantics: 0 if nothing implements it (no trap thunk). */
uint64_t rt64_proc_address(const char *dll, const char *name);
int rt64_is_thunk(uint64_t va);

/* ------------------------------------------------------- threads and calls */
typedef struct RtThread {
    CPU cpu;                    /* must stay first: lifted code gets &t->cpu */
    uint8_t *teb;               /* gs base: NT_TIB/TEB (0x2000 bytes) */
    uint8_t *stack_lo, *stack_hi;
    void *tls_block;            /* this thread's copy of the exe's TLS template */
    uint32_t tid;
    void *user;                 /* free for the kernel32 thread module */
} RtThread;
/* Allocate a guest thread environment (TEB, guest stack, TLS block, CPU) for the
 * calling host thread and make it current. stack_size 0 = the PE's default (1 MB). */
RtThread *rt64_thread_attach(size_t stack_size);
void rt64_thread_detach(RtThread *t);
RtThread *rt64_thread_current(void);
/* Call guest code at va with up to 8 integer args (Win64 ABI) on the current
 * thread's guest stack; returns rax. Re-entrant (callbacks from inside shims). */
uint64_t rt64_call_guest(uint64_t va, int nargs, const uint64_t *args);

/* TEB offsets (x64) */
#define TEB_STACK_BASE     0x08
#define TEB_STACK_LIMIT    0x10
#define TEB_SELF           0x30
#define TEB_CLIENT_PID     0x40
#define TEB_CLIENT_TID     0x48
#define TEB_TLS_POINTER    0x58   /* ThreadLocalStoragePointer: array indexed by the exe's TLS index */
#define TEB_PEB            0x60
#define TEB_LAST_ERROR     0x68
#define TEB_TLS_SLOTS      0x1480 /* TlsSlots[64] */
#define TEB_TLS_EXPANSION  0x1780 /* TlsExpansionSlots (1024 more) */
#define TEB_FLS_DATA       0x17C8
#define TEB_SIZE           0x2000
extern uint8_t *rt64_peb;

/* ------------------------------------------------------------------ memory */
/* Guest heap (HeapAlloc semantics: 16-byte aligned, HEAP_ZERO_MEMORY = 8). */
void *rt64_heap_alloc(void *heap, uint32_t flags, size_t n);
void  rt64_heap_free(void *heap, void *p);
size_t rt64_heap_size(void *p);
void *rt64_process_heap(void);
/* Raw untagged memory from mmap, for runtime-internal guest-visible objects. */
void *rt64_mmap(size_t n);
void  rt64_munmap(void *p, size_t n);

/* ------------------------------------------------------------------ misc */
void rt64_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* Ask the host driver for more lifted code: records va and exits with RT64_EXIT_NEED. */
#define RT64_EXIT_NEED    3
#define RT64_EXIT_TRAP    4
#define RT64_EXIT_MISSING 5     /* an import with no implementation was called */
extern const char *rt64_save_dir;

/* Lifted functions, generated by core/driver.py: sorted by va. */
typedef struct { uint64_t va; void (*fn)(CPU *); } RtFunc;
extern const RtFunc rt64_funcs[];
extern const size_t rt64_nfuncs;
/* A DLL recompiled like the exe (loader.c), e.g. bink2w64.dll: its own function table. */
typedef struct { char name[32]; uint64_t base, size, entry; uint32_t exp_rva, exp_size; const RtFunc *funcs; size_t nfuncs; } RtGuestDll;
const RtGuestDll *rt64_load_guest_dll(const char *path, const char *name, const RtFunc *funcs, size_t nfuncs);
const RtGuestDll *rt64_guest_dll_of(uint64_t va);
const RtGuestDll *rt64_guest_dll_named(const char *name);
uint64_t rt64_guest_dll_export(const RtGuestDll *g, const char *name);

#ifdef __cplusplus
}
#endif
