/* 64-bit kernel32 / ntdll / advapi32 (files, threads, sync, time, strings,
 * locale, system info) for the Spider-Man runtime. KERNEL32 thread.
 *
 * Conventions: win64_shim.h (w64_<Name>, guest pointers are host pointers).
 * Memory/heap/TLS/FLS/module loading/unwinding belong to the CORE thread
 * (runtime/win64/core/, rt64.h); the hooks below are how the two connect. */
#pragma once
#ifndef _GNU_SOURCE
#define _GNU_SOURCE     /* sched_getcpu, CPU_SET, pthread_setname_np */
#endif
#include "win64_shim.h"
#include <stdint.h>
#include <stddef.h>

typedef uint32_t UINT;
typedef int64_t  LPARAM;
/* shims other k32 files call */
BOOL   w64_CloseHandle(HANDLE h);
HANDLE w64_GetStdHandle(DWORD which);

/* ---- setup (called once by the runtime before any guest code) ----
 * game_dir: host path of the game folder; save_dir: host path for saves,
 * settings and the user profile; log_path: runtime log (NULL: stderr only). */
void k32_init(const char *game_dir, const char *save_dir, const char *log_path);

/* ---- hooks the CORE thread fills in (all optional; defaults work for host tests) ----
 * k32_thread_attach: runs first on every thread k32 creates (CreateThread,
 *   threadpool workers, timer/I/O service threads that call guest code), before
 *   any guest code: set up the TEB, gs base, guest stack of `stack_size` bytes
 *   (0 = default), TLS slots, DLL_THREAD_ATTACH callbacks.
 * k32_thread_detach: runs last on those threads (DLL_THREAD_DETACH, free TEB/stack).
 * k32_guest_call: call guest function `fn` with up to 6 integer args (Win64
 *   order rcx, rdx, r8, r9, stack...) and return rax. Default: `fn` is a host
 *   function pointer (host tests).
 * k32_local_alloc: allocator matching LocalFree/GlobalFree/HeapFree(GetProcessHeap)
 *   for memory k32 hands to the game (FormatMessage ALLOCATE_BUFFER,
 *   GetEnvironmentStringsW). Default: malloc. k32_local_free is its pair.
 * k32_exit: called by ExitProcess/TerminateProcess(self) before _exit. */
extern void     (*k32_thread_attach)(size_t stack_size);
extern void     (*k32_thread_detach)(void);
extern uint64_t (*k32_guest_call)(uint64_t fn, int nargs, const uint64_t *args);
extern void    *(*k32_local_alloc)(size_t n);
extern void     (*k32_local_free)(void *p);   /* matches k32_local_alloc (FreeEnvironmentStrings). Default: free */
extern void     (*k32_exit)(int code);

/* ---- what the CORE thread can read ---- */
/* The game folder as the game sees it (Windows form, no trailing backslash), for
 * GetModuleFileName: "C:\\Program Files (x86)\\Steam\\steamapps\\common\\Marvel's Spider-Man Remastered". */
extern const char k32_win_game_dir[];
/* The filter set by SetUnhandledExceptionFilter (guest pointer or 0). */
uint64_t k32_unhandled_filter(void);
/* Windows-style id of the calling thread (also GetCurrentThreadId). */
DWORD k32_current_tid(void);
/* Number of CPUs the game is told about (the device's cores). */
DWORD k32_ncpu(void);
/* Last-error slot of the calling thread (the CORE may mirror it into TEB+0x68). */
DWORD *k32_last_error_slot(void);

/* ---- path mapping (also used by other runtime files) ----
 * Windows path (UTF-8, absolute or relative to the current directory) to a host
 * path, components matched case-insensitively against what exists.
 * Returns 1 when the whole path exists, 0 when (some of) it doesn't; *out is
 * filled either way (missing components keep the game's spelling). */
int k32_host_path(const char *win, char *out, size_t n);
/* Windows full path (normalised, "C:\..." form) of a possibly relative path. */
void k32_win_full_path(const char *win, char *out, size_t n);
/* Forget cached listings of `host_dir` (after creating/removing entries in it). */
void k32_dircache_forget(const char *host_dir);

/* ---- small shared helpers ---- */
size_t k32_w_to_utf8(const WCHAR *w, char *out, size_t n);       /* NUL-terminated */
size_t k32_utf8_to_w(const char *s, WCHAR *out, size_t n);       /* returns chars written incl NUL */
uint64_t k32_now_100ns(void);                                    /* monotonic */
uint64_t k32_filetime_from_unix(int64_t sec, long nsec);

/* Shim tables (NULL-terminated), one per file. */
extern const W64Shim w64_k32_sync_shims[], w64_k32_thread_shims[], w64_k32_file_shims[],
                     w64_k32_time_shims[], w64_k32_str_shims[], w64_k32_sys_shims[];

/* ---- internal (k32_*.c only) ---- */
#ifdef K32_INTERNAL
#include <pthread.h>
#include <stdatomic.h>

enum { OT_NONE, OT_EVENT, OT_MUTEX, OT_SEM, OT_THREAD, OT_TIMER, OT_FILE, OT_FIND, OT_PROCESS, OT_CONSOLE };

typedef struct K32Waiter K32Waiter;
typedef struct K32Thread K32Thread;
typedef struct K32Obj {
    int type;
    int refs;                        /* handles + internal references */
    char *name;                      /* named objects share by name */
    K32Waiter **waiters; int nwait, capwait;
    /* event / timer */
    int signaled, manual;
    /* mutex */
    DWORD owner; int recursion;
    /* semaphore */
    LONG count, max;
    /* timer */
    uint64_t due, period;            /* monotonic 100ns; period 100ns (0 one-shot) */
    int armed; uint64_t apc, apc_arg; K32Thread *apc_thread;
    /* thread */
    K32Thread *thread;
    /* file */
    int fd; int overlapped; int delete_on_close; char *host_path; int is_dir;
    void *varch;                     /* game_lowlod.c: archive read through the lowest-detail model rewrite */
    int std_kind;                    /* console handles: -10/-11/-12 */
    _Atomic int io_pending;          /* async requests in flight */
    int stream;                      /* device socket (ds4.c): no offsets, one message per read/write */
    int nocache;                     /* 0.1.114: game archive: data read is dropped from the file cache (rt64_io_nocache) */
    /* find */
    void *find;
} K32Obj;

struct K32Thread {
    DWORD tid; pid_t host_tid; pthread_t pt;
    K32Obj *obj;                     /* the thread object (signaled at exit) */
    K32Waiter *waiter;
    int suspend; pthread_cond_t resume_cv;
    DWORD exit_code; int exited;
    int priority; uint64_t affinity;
    /* APC queue (under g_k32_lock) */
    struct K32Apc *apc_head, *apc_tail;
    uint64_t start, param; size_t stack;
};
struct K32Waiter { pthread_cond_t cv; K32Thread *thread; int alertable; };
typedef struct K32Apc { struct K32Apc *next; uint64_t fn; int nargs; uint64_t a[3]; } K32Apc;

extern pthread_mutex_t g_k32_lock;   /* guards every kernel object, waiter and APC queue */
K32Obj *k32_obj_new(int type);
HANDLE  k32_handle_new(K32Obj *o);   /* takes one reference */
K32Obj *k32_handle_get(HANDLE h);    /* NULL if invalid (pseudo handles resolved) */
void    k32_obj_ref(K32Obj *o);
void    k32_obj_unref(K32Obj *o);    /* caller holds g_k32_lock */
void    k32_obj_wake(K32Obj *o);     /* caller holds g_k32_lock: re-check every waiter on o */
K32Thread *k32_self(void);           /* the calling thread's record (made on first use) */
void    k32_queue_apc(K32Thread *t, uint64_t fn, int nargs, uint64_t a0, uint64_t a1, uint64_t a2); /* lock held */
int     k32_run_apcs(K32Thread *t);  /* lock NOT held; returns number run */
DWORD   k32_wait(DWORD n, K32Obj *const *objs, int all, DWORD ms, int alertable); /* lock NOT held */
uint64_t k32_call(uint64_t fn, int n, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3);
void    k32_timer_arm(K32Obj *t);    /* lock held: (re)start the timer service for a timer */
void    k32_service_start(void);
#define K32_ERR(e) w64_set_last_error(e)
#endif

/* Win32 constants used across the files */
#define WAIT_OBJECT_0       0u
#define WAIT_ABANDONED_0    0x80u
#define WAIT_IO_COMPLETION  0xC0u
#define WAIT_TIMEOUT        258u
#define WAIT_FAILED         0xFFFFFFFFu
#define INFINITE            0xFFFFFFFFu
#define STILL_ACTIVE        259u
#define ERROR_FILE_NOT_FOUND     2u
#define ERROR_PATH_NOT_FOUND     3u
#define ERROR_ACCESS_DENIED      5u
#define ERROR_INVALID_HANDLE     6u
#define ERROR_NOT_ENOUGH_MEMORY  8u
#define ERROR_NO_MORE_FILES      18u
#define ERROR_SHARING_VIOLATION  32u
#define ERROR_HANDLE_EOF         38u
#define ERROR_FILE_EXISTS        80u
#define ERROR_INVALID_PARAMETER  87u
#define ERROR_BROKEN_PIPE        109u
#define ERROR_INSUFFICIENT_BUFFER 122u
#define ERROR_DIR_NOT_EMPTY      145u
#define ERROR_ALREADY_EXISTS     183u
#define ERROR_ENVVAR_NOT_FOUND   203u
#define ERROR_MORE_DATA_K32      234u
#define ERROR_NOT_OWNER          288u
#define ERROR_TOO_MANY_POSTS     298u
#define ERROR_IO_INCOMPLETE      996u
#define ERROR_IO_PENDING         997u
#define ERROR_NO_UNICODE_TRANSLATION 1113u
#define ERROR_TIMEOUT            1460u
#define ERROR_DISK_FULL          112u
