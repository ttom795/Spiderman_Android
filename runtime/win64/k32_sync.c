/* Kernel objects, handles, waits, APCs, and the user-mode locks
 * (critical sections, SRW locks, condition variables, init-once, SLists).
 *
 * Kernel objects (events, mutexes, semaphores, threads, timers, files) live
 * behind one lock, g_k32_lock, held only briefly. A waiting thread registers
 * its K32Waiter (a condvar on g_k32_lock) on each object it waits for; a
 * signal wakes just those waiters, which re-check. User-mode locks don't touch
 * the kernel lock: they are futexes on the game's own memory, sized as on
 * Windows (CRITICAL_SECTION 40 bytes, SRWLOCK / CONDITION_VARIABLE / INIT_ONCE
 * 8 bytes, SLIST_HEADER 16 bytes). */
#define K32_INTERNAL
#include "k32.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <errno.h>
#include <time.h>
#include <limits.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <linux/futex.h>

pthread_mutex_t g_k32_lock = PTHREAD_MUTEX_INITIALIZER;
uint64_t rt64_wait_t0(void); void rt64_wait_done(uint64_t t0, int kind);   /* core/threads.c: main-thread wait log */

/* ------------------------------------------------------------- handles */
#define H_BASE 0x1000u                       /* handle = H_BASE + 4*index (Windows-looking) */
static K32Obj **g_tab; static uint32_t g_ntab, g_captab, g_free_hint;
static struct { char *name; K32Obj *o; } *g_names; static int g_nnames, g_capnames;

K32Obj *k32_obj_new(int type) {
    K32Obj *o = calloc(1, sizeof *o);
    o->type = type; o->fd = -1;
    return o;
}
void k32_obj_ref(K32Obj *o) { o->refs++; }
static void obj_destroy(K32Obj *o);
void k32_obj_unref(K32Obj *o) { if (--o->refs <= 0) obj_destroy(o); }

HANDLE k32_handle_new(K32Obj *o) {
    pthread_mutex_lock(&g_k32_lock);
    uint32_t i = g_free_hint;
    for (; i < g_ntab && g_tab[i]; i++) {}
    if (i == g_ntab) {
        if (g_ntab == g_captab) { g_captab = g_captab ? g_captab * 2 : 256; g_tab = realloc(g_tab, g_captab * sizeof *g_tab); }
        g_ntab++;
    }
    g_tab[i] = o; o->refs++; g_free_hint = i + 1;
    pthread_mutex_unlock(&g_k32_lock);
    return (HANDLE)(uintptr_t)(H_BASE + 4 * i);
}
static K32Obj *g_proc_obj;
static K32Obj *handle_get_locked(HANDLE h) {
    uintptr_t v = (uintptr_t)h;
    if (v == (uintptr_t)-1) return g_proc_obj;                    /* GetCurrentProcess() */
    if (v == (uintptr_t)-2) return k32_self()->obj;               /* GetCurrentThread() */
    if (v < H_BASE || (v - H_BASE) & 3) return NULL;
    uint32_t i = (uint32_t)((v - H_BASE) / 4);
    return i < g_ntab ? g_tab[i] : NULL;
}
K32Obj *k32_handle_get(HANDLE h) {
    if ((uintptr_t)h == (uintptr_t)-2) return k32_self()->obj;   /* k32_self may take the lock */
    pthread_mutex_lock(&g_k32_lock);
    K32Obj *o = handle_get_locked(h);
    pthread_mutex_unlock(&g_k32_lock);
    return o;
}
static void name_drop(K32Obj *o) {
    for (int i = 0; i < g_nnames; i++) if (g_names[i].o == o) { g_names[i] = g_names[--g_nnames]; break; }
}
extern void k32_file_close(K32Obj *o);     /* k32_file.c */
extern void k32_find_free(void *f);
static void obj_destroy(K32Obj *o) {
    if (o->name) { name_drop(o); free(o->name); }
    if (o->type == OT_FILE) k32_file_close(o);
    if (o->type == OT_FIND && o->find) k32_find_free(o->find);
    free(o->waiters);
    free(o);
}
BOOL w64_CloseHandle(HANDLE h) {
    uintptr_t v = (uintptr_t)h;
    if (v == (uintptr_t)-1 || v == (uintptr_t)-2) return TRUE;
    pthread_mutex_lock(&g_k32_lock);
    uint32_t i = (uint32_t)((v - H_BASE) / 4);
    if (v < H_BASE || (v - H_BASE) & 3 || i >= g_ntab || !g_tab[i]) {
        pthread_mutex_unlock(&g_k32_lock); K32_ERR(ERROR_INVALID_HANDLE); return FALSE;
    }
    K32Obj *o = g_tab[i]; g_tab[i] = NULL; if (i < g_free_hint) g_free_hint = i;
    k32_obj_unref(o);
    pthread_mutex_unlock(&g_k32_lock);
    return TRUE;
}
BOOL w64_DuplicateHandle(HANDLE sp, HANDLE src, HANDLE dp, HANDLE *dst, DWORD access, BOOL inherit, DWORD opts) {
    (void)sp; (void)dp; (void)access; (void)inherit;
    K32Obj *o = k32_handle_get(src);
    if (!o) { K32_ERR(ERROR_INVALID_HANDLE); return FALSE; }
    if (dst) *dst = k32_handle_new(o);
    if (opts & 1) w64_CloseHandle(src);                          /* DUPLICATE_CLOSE_SOURCE */
    return TRUE;
}

/* Named object lookup (lock held). Names are case-sensitive on Windows. */
static K32Obj *named_find(const char *name, int type) {
    for (int i = 0; i < g_nnames; i++) if (!strcmp(g_names[i].name, name) && g_names[i].o->type == type) return g_names[i].o;
    return NULL;
}
static void named_add(K32Obj *o, const char *name) {
    if (g_nnames == g_capnames) { g_capnames = g_capnames ? g_capnames * 2 : 16; g_names = realloc(g_names, g_capnames * sizeof *g_names); }
    o->name = strdup(name); g_names[g_nnames].name = o->name; g_names[g_nnames].o = o; g_nnames++;
}
/* Create-or-open by name: returns a handle; sets ERROR_ALREADY_EXISTS when opened. */
static HANDLE create_named(K32Obj *o, const char *name) {
    if (name && *name) {
        pthread_mutex_lock(&g_k32_lock);
        K32Obj *ex = named_find(name, o->type);
        if (ex) { pthread_mutex_unlock(&g_k32_lock); free(o); HANDLE h = k32_handle_new(ex); K32_ERR(ERROR_ALREADY_EXISTS); return h; }
        named_add(o, name);
        pthread_mutex_unlock(&g_k32_lock);
    }
    HANDLE h = k32_handle_new(o);
    K32_ERR(0);
    return h;
}

/* ----------------------------------------------------------- waiting */
static void waiter_add(K32Obj *o, K32Waiter *w) {
    if (o->nwait == o->capwait) { o->capwait = o->capwait ? o->capwait * 2 : 4; o->waiters = realloc(o->waiters, o->capwait * sizeof *o->waiters); }
    o->waiters[o->nwait++] = w;
}
static void waiter_del(K32Obj *o, K32Waiter *w) {
    for (int i = 0; i < o->nwait; i++) if (o->waiters[i] == w) { o->waiters[i] = o->waiters[--o->nwait]; return; }
}
void k32_obj_wake(K32Obj *o) {
    for (int i = 0; i < o->nwait; i++) pthread_cond_signal(&o->waiters[i]->cv);
}
static int obj_ready(K32Obj *o, DWORD tid) {
    switch (o->type) {
    case OT_EVENT: case OT_TIMER: return o->signaled;
    case OT_MUTEX: return o->owner == 0 || o->owner == tid;
    case OT_SEM: return o->count > 0;
    case OT_THREAD: return o->thread && o->thread->exited;
    case OT_PROCESS: return 0;
    case OT_FILE: return atomic_load(&o->io_pending) == 0;   /* GetOverlappedResult without an event */
    default: return 1;
    }
}
static void obj_take(K32Obj *o, DWORD tid) {
    switch (o->type) {
    case OT_EVENT: if (!o->manual) o->signaled = 0; break;
    case OT_TIMER: if (!o->manual) o->signaled = 0; break;
    case OT_MUTEX: o->owner = tid; o->recursion++; break;
    case OT_SEM: o->count--; break;
    default: break;
    }
}
static void deadline_of(DWORD ms, struct timespec *ts) {
    clock_gettime(CLOCK_MONOTONIC, ts);
    ts->tv_sec += ms / 1000; ts->tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts->tv_nsec >= 1000000000L) { ts->tv_sec++; ts->tv_nsec -= 1000000000L; }
}
DWORD k32_wait(DWORD n, K32Obj *const *objs, int all, DWORD ms, int alertable) {
    K32Thread *self = k32_self();
    DWORD tid = self->tid;
    struct timespec dl; if (ms != INFINITE) deadline_of(ms, &dl);
    pthread_mutex_lock(&g_k32_lock);
    for (;;) {
        if (alertable && self->apc_head) {
            pthread_mutex_unlock(&g_k32_lock);
            k32_run_apcs(self);
            return WAIT_IO_COMPLETION;
        }
        if (all) {
            DWORD i = 0;
            for (; i < n; i++) if (!obj_ready(objs[i], tid)) break;
            if (i == n) { for (i = 0; i < n; i++) obj_take(objs[i], tid); pthread_mutex_unlock(&g_k32_lock); return WAIT_OBJECT_0; }
        } else {
            for (DWORD i = 0; i < n; i++)
                if (obj_ready(objs[i], tid)) { obj_take(objs[i], tid); pthread_mutex_unlock(&g_k32_lock); return WAIT_OBJECT_0 + i; }
        }
        if (ms == 0) { pthread_mutex_unlock(&g_k32_lock); return WAIT_TIMEOUT; }
        self->waiter->alertable = alertable;
        for (DWORD i = 0; i < n; i++) waiter_add(objs[i], self->waiter);
        uint64_t wt0 = rt64_wait_t0();
        int r = ms == INFINITE ? pthread_cond_wait(&self->waiter->cv, &g_k32_lock)
                               : pthread_cond_timedwait(&self->waiter->cv, &g_k32_lock, &dl);
        rt64_wait_done(wt0, 0);
        for (DWORD i = 0; i < n; i++) waiter_del(objs[i], self->waiter);
        self->waiter->alertable = 0;
        if (r == ETIMEDOUT) {
            /* one last look, so a signal racing the timeout isn't lost */
            int ok = all;
            for (DWORD i = 0; i < n; i++) { int rd = obj_ready(objs[i], tid); if (all) ok &= rd; else if (rd) { obj_take(objs[i], tid); pthread_mutex_unlock(&g_k32_lock); return WAIT_OBJECT_0 + i; } }
            if (all && ok) { for (DWORD i = 0; i < n; i++) obj_take(objs[i], tid); pthread_mutex_unlock(&g_k32_lock); return WAIT_OBJECT_0; }
            pthread_mutex_unlock(&g_k32_lock);
            return WAIT_TIMEOUT;
        }
    }
}
static DWORD wait_handles(DWORD n, const HANDLE *hs, BOOL all, DWORD ms, BOOL alertable) {
    K32Obj *objs[64];
    if (n == 0 || n > 64) { K32_ERR(ERROR_INVALID_PARAMETER); return WAIT_FAILED; }
    for (DWORD i = 0; i < n; i++) if (!(objs[i] = k32_handle_get(hs[i]))) { K32_ERR(ERROR_INVALID_HANDLE); return WAIT_FAILED; }
    return k32_wait(n, objs, all, ms, alertable);
}
DWORD w64_WaitForSingleObject(HANDLE h, DWORD ms) { return wait_handles(1, &h, FALSE, ms, FALSE); }
DWORD w64_WaitForSingleObjectEx(HANDLE h, DWORD ms, BOOL alertable) { return wait_handles(1, &h, FALSE, ms, alertable); }
DWORD w64_WaitForMultipleObjects(DWORD n, const HANDLE *hs, BOOL all, DWORD ms) { return wait_handles(n, hs, all, ms, FALSE); }
DWORD w64_WaitForMultipleObjectsEx(DWORD n, const HANDLE *hs, BOOL all, DWORD ms, BOOL alertable) { return wait_handles(n, hs, all, ms, alertable); }

/* ---------------------------------------------------------------- APCs */
void k32_queue_apc(K32Thread *t, uint64_t fn, int nargs, uint64_t a0, uint64_t a1, uint64_t a2) {
    K32Apc *a = calloc(1, sizeof *a);
    a->fn = fn; a->nargs = nargs; a->a[0] = a0; a->a[1] = a1; a->a[2] = a2;
    if (t->apc_tail) t->apc_tail->next = a; else t->apc_head = a;
    t->apc_tail = a;
    if (t->waiter && t->waiter->alertable) pthread_cond_signal(&t->waiter->cv);
}
int k32_run_apcs(K32Thread *t) {
    int n = 0;
    for (;;) {
        pthread_mutex_lock(&g_k32_lock);
        K32Apc *a = t->apc_head;
        if (a) { t->apc_head = a->next; if (!t->apc_head) t->apc_tail = NULL; }
        pthread_mutex_unlock(&g_k32_lock);
        if (!a) return n;
        k32_call(a->fn, a->nargs, a->a[0], a->a[1], a->a[2], 0);
        free(a); n++;
    }
}
DWORD w64_QueueUserAPC(uint64_t fn, HANDLE thread, ULONG_PTR data) {
    K32Obj *o = k32_handle_get(thread);
    if (!o || o->type != OT_THREAD || !o->thread) { K32_ERR(ERROR_INVALID_HANDLE); return 0; }
    pthread_mutex_lock(&g_k32_lock);
    k32_queue_apc(o->thread, fn, 1, data, 0, 0);
    pthread_mutex_unlock(&g_k32_lock);
    return 1;
}

/* ------------------------------------------------- events, mutexes, sems */
static HANDLE mk_event(BOOL manual, BOOL initial, const char *name) {
    K32Obj *o = k32_obj_new(OT_EVENT); o->manual = manual ? 1 : 0; o->signaled = initial ? 1 : 0;
    return create_named(o, name);
}
HANDLE w64_CreateEventA(void *sa, BOOL manual, BOOL initial, LPCSTR name) { (void)sa; return mk_event(manual, initial, name); }
HANDLE w64_CreateEventW(void *sa, BOOL manual, BOOL initial, LPCWSTR name) {
    char n[512]; (void)sa; if (name) k32_w_to_utf8(name, n, sizeof n); return mk_event(manual, initial, name ? n : NULL);
}
HANDLE w64_CreateEventExW(void *sa, LPCWSTR name, DWORD flags, DWORD access) {
    char n[512]; (void)sa; (void)access; if (name) k32_w_to_utf8(name, n, sizeof n);
    return mk_event(flags & 1, flags & 2, name ? n : NULL);       /* CREATE_EVENT_MANUAL_RESET / INITIAL_SET */
}
static BOOL event_set(HANDLE h, int v) {
    pthread_mutex_lock(&g_k32_lock);
    K32Obj *o = handle_get_locked(h);
    if (!o || o->type != OT_EVENT) { pthread_mutex_unlock(&g_k32_lock); K32_ERR(ERROR_INVALID_HANDLE); return FALSE; }
    o->signaled = v;
    if (v) k32_obj_wake(o);
    pthread_mutex_unlock(&g_k32_lock);
    return TRUE;
}
BOOL w64_SetEvent(HANDLE h) { return event_set(h, 1); }
BOOL w64_ResetEvent(HANDLE h) { return event_set(h, 0); }

static HANDLE mk_mutex(BOOL own, const char *name) {
    K32Obj *o = k32_obj_new(OT_MUTEX);
    if (own) { o->owner = k32_current_tid(); o->recursion = 1; }
    return create_named(o, name);
}
HANDLE w64_CreateMutexA(void *sa, BOOL own, LPCSTR name) { (void)sa; return mk_mutex(own, name); }
HANDLE w64_CreateMutexW(void *sa, BOOL own, LPCWSTR name) {
    char n[512]; (void)sa; if (name) k32_w_to_utf8(name, n, sizeof n); return mk_mutex(own, name ? n : NULL);
}
BOOL w64_ReleaseMutex(HANDLE h) {
    DWORD tid = k32_current_tid();
    pthread_mutex_lock(&g_k32_lock);
    K32Obj *o = handle_get_locked(h);
    if (!o || o->type != OT_MUTEX) { pthread_mutex_unlock(&g_k32_lock); K32_ERR(ERROR_INVALID_HANDLE); return FALSE; }
    if (o->owner != tid) { pthread_mutex_unlock(&g_k32_lock); K32_ERR(ERROR_NOT_OWNER); return FALSE; }
    if (--o->recursion == 0) { o->owner = 0; k32_obj_wake(o); }
    pthread_mutex_unlock(&g_k32_lock);
    return TRUE;
}

static HANDLE mk_sem(LONG init, LONG max, const char *name) {
    if (max <= 0 || init < 0 || init > max) { K32_ERR(ERROR_INVALID_PARAMETER); return NULL; }
    K32Obj *o = k32_obj_new(OT_SEM); o->count = init; o->max = max;
    return create_named(o, name);
}
HANDLE w64_CreateSemaphoreA(void *sa, LONG init, LONG max, LPCSTR name) { (void)sa; return mk_sem(init, max, name); }
HANDLE w64_CreateSemaphoreW(void *sa, LONG init, LONG max, LPCWSTR name) {
    char n[512]; (void)sa; if (name) k32_w_to_utf8(name, n, sizeof n); return mk_sem(init, max, name ? n : NULL);
}
HANDLE w64_CreateSemaphoreExW(void *sa, LONG init, LONG max, LPCWSTR name, DWORD flags, DWORD access) {
    (void)flags; (void)access; return w64_CreateSemaphoreW(sa, init, max, name);
}
BOOL w64_ReleaseSemaphore(HANDLE h, LONG n, LONG *prev) {
    pthread_mutex_lock(&g_k32_lock);
    K32Obj *o = handle_get_locked(h);
    if (!o || o->type != OT_SEM) { pthread_mutex_unlock(&g_k32_lock); K32_ERR(ERROR_INVALID_HANDLE); return FALSE; }
    if (n <= 0 || o->count + n > o->max) { pthread_mutex_unlock(&g_k32_lock); K32_ERR(ERROR_TOO_MANY_POSTS); return FALSE; }
    if (prev) *prev = o->count;
    o->count += n;
    k32_obj_wake(o);
    pthread_mutex_unlock(&g_k32_lock);
    return TRUE;
}

/* 0.1.139: one round of the game's frame-sync wait loop (PRE_PATCH 0x141D2B896, tools/lift64/lift64.py): sleep
 * 50 us instead of spinning. RT64_SPIN_REST=0 spins as before. */
void rt64_spin_rest(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("RT64_SPIN_REST"); on = !(e && *e == '0'); }
    if (!on) return;
    struct timespec d = { 0, 50000 };
    nanosleep(&d, NULL);
}
/* ------------------------------------------------------------ futexes */
uint64_t rt64_wait_t0(void); void rt64_wait_done(uint64_t t0, int kind);   /* core/threads.c: main-thread wait log */
static int futex_wait(_Atomic uint32_t *a, uint32_t v, const struct timespec *rel) {
    uint64_t t0 = rt64_wait_t0();
    int r = (int)syscall(SYS_futex, (uint32_t *)a, FUTEX_WAIT_PRIVATE, v, rel, NULL, 0);
    int e = errno; rt64_wait_done(t0, 1); errno = e;
    return r;
}
static void futex_wake(_Atomic uint32_t *a, int n) { syscall(SYS_futex, (uint32_t *)a, FUTEX_WAKE_PRIVATE, n, NULL, NULL, 0); }

/* --------------------------------------------------- critical sections
 * Layout (x64): DebugInfo +0, LockCount +8, RecursionCount +12,
 * OwningThread +16, LockSemaphore +24, SpinCount +32. LockCount is the futex
 * (0 free, 1 held, 2 held with waiters); OwningThread holds the Windows tid. */
typedef struct { void *debug; _Atomic uint32_t lock; LONG recursion; _Atomic uint64_t owner; void *sem; uint64_t spin; } CS;
static void cs_lock_word(_Atomic uint32_t *w, uint64_t spin) {
    uint32_t c = 0;
    for (uint64_t i = 0; i <= spin; i++) { c = 0; if (atomic_compare_exchange_strong(w, &c, 1)) return; }
    if (c != 2) c = atomic_exchange(w, 2);
    while (c != 0) { futex_wait(w, 2, NULL); c = atomic_exchange(w, 2); }
}
static void cs_unlock_word(_Atomic uint32_t *w) {
    if (atomic_fetch_sub(w, 1) != 1) { atomic_store(w, 0); futex_wake(w, 1); }
}
void w64_InitializeCriticalSection(CS *cs) { memset(cs, 0, sizeof *cs); }
BOOL w64_InitializeCriticalSectionAndSpinCount(CS *cs, DWORD spin) { memset(cs, 0, sizeof *cs); cs->spin = spin & 0xFFFFFF; if (cs->spin > 4000) cs->spin = 4000; return TRUE; }
BOOL w64_InitializeCriticalSectionEx(CS *cs, DWORD spin, DWORD flags) { (void)flags; return w64_InitializeCriticalSectionAndSpinCount(cs, spin); }
void w64_DeleteCriticalSection(CS *cs) { (void)cs; }
void w64_EnterCriticalSection(CS *cs) {
    uint64_t me = k32_current_tid();
    if (atomic_load_explicit(&cs->owner, memory_order_relaxed) == me) { cs->recursion++; return; }
    cs_lock_word(&cs->lock, cs->spin);
    atomic_store_explicit(&cs->owner, me, memory_order_relaxed); cs->recursion = 1;
}
BOOL w64_TryEnterCriticalSection(CS *cs) {
    uint64_t me = k32_current_tid();
    if (atomic_load_explicit(&cs->owner, memory_order_relaxed) == me) { cs->recursion++; return TRUE; }
    uint32_t z = 0;
    if (!atomic_compare_exchange_strong(&cs->lock, &z, 1)) return FALSE;
    atomic_store_explicit(&cs->owner, me, memory_order_relaxed); cs->recursion = 1;
    return TRUE;
}
void w64_LeaveCriticalSection(CS *cs) {
    if (--cs->recursion > 0) return;
    atomic_store_explicit(&cs->owner, 0, memory_order_relaxed);
    cs_unlock_word(&cs->lock);
}

/* ---------------------------------------------------------- SRW locks
 * The low 32 bits of the 8-byte SRWLOCK: bit 0 writer, bit 31 waiters,
 * bits 1..30 reader count (in steps of 2). */
#define SRW_W 1u
#define SRW_WAIT 0x80000000u
#define SRW_R 2u
#define SRW_RMASK 0x7FFFFFFEu
typedef struct { _Atomic uint32_t s; uint32_t pad; } SRW;
void w64_InitializeSRWLock(SRW *l) { atomic_store(&l->s, 0); l->pad = 0; }
void w64_AcquireSRWLockExclusive(SRW *l) {
    for (int spin = 0;; spin++) {
        uint32_t s = atomic_load(&l->s);
        if (!(s & (SRW_W | SRW_RMASK))) { if (atomic_compare_exchange_weak(&l->s, &s, s | SRW_W)) return; continue; }
        if (spin < 64) continue;
        if (!(s & SRW_WAIT) && !atomic_compare_exchange_weak(&l->s, &s, s | SRW_WAIT)) continue;
        futex_wait(&l->s, s | SRW_WAIT, NULL);
    }
}
void w64_ReleaseSRWLockExclusive(SRW *l) {
    uint32_t s = atomic_fetch_and(&l->s, ~(SRW_W | SRW_WAIT));
    if (s & SRW_WAIT) futex_wake(&l->s, INT_MAX);
}
void w64_AcquireSRWLockShared(SRW *l) {
    for (int spin = 0;; spin++) {
        uint32_t s = atomic_load(&l->s);
        if (!(s & SRW_W)) { if (atomic_compare_exchange_weak(&l->s, &s, s + SRW_R)) return; continue; }
        if (spin < 64) continue;
        if (!(s & SRW_WAIT) && !atomic_compare_exchange_weak(&l->s, &s, s | SRW_WAIT)) continue;
        futex_wait(&l->s, s | SRW_WAIT, NULL);
    }
}
/* Non-blocking forms (looked up with GetProcAddress by the game's CRT). */
uint8_t w64_TryAcquireSRWLockExclusive(SRW *l) {
    uint32_t s = atomic_load(&l->s);
    while (!(s & (SRW_W | SRW_RMASK)))
        if (atomic_compare_exchange_weak(&l->s, &s, s | SRW_W)) return 1;
    return 0;
}
uint8_t w64_TryAcquireSRWLockShared(SRW *l) {
    uint32_t s = atomic_load(&l->s);
    while (!(s & SRW_W))
        if (atomic_compare_exchange_weak(&l->s, &s, s + SRW_R)) return 1;
    return 0;
}
void w64_ReleaseSRWLockShared(SRW *l) {
    uint32_t s = atomic_fetch_sub(&l->s, SRW_R) - SRW_R;
    if (!(s & SRW_RMASK) && (s & SRW_WAIT)) {
        uint32_t t = s;
        if (atomic_compare_exchange_strong(&l->s, &t, s & ~SRW_WAIT)) futex_wake(&l->s, INT_MAX);
        else futex_wake(&l->s, INT_MAX);
    }
}

/* -------------------------------------------------- condition variables */
/* 0.1.139: the second word counts the threads asleep on it, so a wake with nobody waiting is no system call
 * (the 0.1.135 profile: libc's syscall(), i.e. these futex calls, 4-6% of all CPU samples). Sleeper: count up,
 * then the kernel compares seq; waker: seq up, then reads the count. Both are full barriers, so either the
 * sleeper sees the new seq and does not sleep, or the waker sees the count and wakes it. */
typedef struct { _Atomic uint32_t seq; _Atomic uint32_t sleepers; } CV;
void w64_InitializeConditionVariable(CV *c) { atomic_store(&c->seq, 0); atomic_store(&c->sleepers, 0); }
void w64_WakeConditionVariable(CV *c) { atomic_fetch_add(&c->seq, 1); if (atomic_load(&c->sleepers)) futex_wake(&c->seq, 1); }
void w64_WakeAllConditionVariable(CV *c) { atomic_fetch_add(&c->seq, 1); if (atomic_load(&c->sleepers)) futex_wake(&c->seq, INT_MAX); }
static int cv_sleep(CV *c, uint32_t seq, DWORD ms) {
    struct timespec rel, *rp = NULL;
    if (ms != INFINITE) { rel.tv_sec = ms / 1000; rel.tv_nsec = (long)(ms % 1000) * 1000000L; rp = &rel; }
    atomic_fetch_add(&c->sleepers, 1);
    int r = futex_wait(&c->seq, seq, rp);
    int e = errno;
    atomic_fetch_sub(&c->sleepers, 1);
    errno = e;
    return !(r < 0 && e == ETIMEDOUT);
}
BOOL w64_SleepConditionVariableCS(CV *c, CS *cs, DWORD ms) {
    uint32_t seq = atomic_load(&c->seq);
    LONG rec = cs->recursion; cs->recursion = 1;
    w64_LeaveCriticalSection(cs);
    int ok = cv_sleep(c, seq, ms);
    w64_EnterCriticalSection(cs); cs->recursion = rec;
    if (!ok) { K32_ERR(ERROR_TIMEOUT); return FALSE; }
    return TRUE;
}
BOOL w64_SleepConditionVariableSRW(CV *c, SRW *l, DWORD ms, uint32_t flags) {
    uint32_t seq = atomic_load(&c->seq);
    int shared = flags & 1;                                       /* CONDITION_VARIABLE_LOCKMODE_SHARED */
    if (shared) w64_ReleaseSRWLockShared(l); else w64_ReleaseSRWLockExclusive(l);
    int ok = cv_sleep(c, seq, ms);
    if (shared) w64_AcquireSRWLockShared(l); else w64_AcquireSRWLockExclusive(l);
    if (!ok) { K32_ERR(ERROR_TIMEOUT); return FALSE; }
    return TRUE;
}

/* ------------------------------------------------------------ init once
 * The 8-byte INIT_ONCE: 0 not run, 1 running, (ctx & ~3) | 2 done. */
BOOL w64_InitOnceExecuteOnce(_Atomic uint64_t *once, uint64_t fn, void *param, void **ctx) {
    for (;;) {
        uint64_t v = atomic_load(once);
        if ((v & 3) == 2) { if (ctx) *ctx = (void *)(uintptr_t)(v & ~(uint64_t)3); return TRUE; }
        if (v == 0) {
            uint64_t z = 0;
            if (!atomic_compare_exchange_strong(once, &z, 1)) continue;
            void *c = NULL;
            BOOL ok = (BOOL)k32_call(fn, 3, (uint64_t)(uintptr_t)once, (uint64_t)(uintptr_t)param, (uint64_t)(uintptr_t)&c, 0);
            atomic_store(once, ok ? (((uint64_t)(uintptr_t)c & ~(uint64_t)3) | 2) : 0);
            futex_wake((_Atomic uint32_t *)once, INT_MAX);
            if (ok && ctx) *ctx = c;
            return ok;
        }
        futex_wait((_Atomic uint32_t *)once, (uint32_t)v, NULL);   /* v == 1: someone is running it */
    }
}

/* ---------------------------------------------------------------- SLists
 * SLIST_HEADER (16 bytes): first entry pointer at +0, depth at +8. One lock
 * for all lists keeps them ABA-safe; they're used for small free lists. */
static pthread_mutex_t g_slist_lock = PTHREAD_MUTEX_INITIALIZER;
typedef struct { void *first; uint64_t depth; } SLH;
void w64_InitializeSListHead(SLH *h) { h->first = NULL; h->depth = 0; }
void *w64_InterlockedPushEntrySList(SLH *h, void **entry) {
    pthread_mutex_lock(&g_slist_lock);
    void *prev = h->first; *entry = prev; h->first = entry; h->depth++;
    pthread_mutex_unlock(&g_slist_lock);
    return prev;
}
void *w64_InterlockedFlushSList(SLH *h) {
    pthread_mutex_lock(&g_slist_lock);
    void *f = h->first; h->first = NULL; h->depth = 0;
    pthread_mutex_unlock(&g_slist_lock);
    return f;
}

void k32_sync_init(void) {
    g_proc_obj = k32_obj_new(OT_PROCESS); g_proc_obj->refs = 1 << 30;
}

const W64Shim w64_k32_sync_shims[] = {
#define K(n) W64_SHIM("KERNEL32.dll", n),
    K(CloseHandle) K(DuplicateHandle)
    K(WaitForSingleObject) K(WaitForSingleObjectEx) K(WaitForMultipleObjects) K(WaitForMultipleObjectsEx)
    K(QueueUserAPC)
    K(CreateEventA) K(CreateEventW) K(CreateEventExW) K(SetEvent) K(ResetEvent)
    K(CreateMutexA) K(CreateMutexW) K(ReleaseMutex)
    K(CreateSemaphoreA) K(CreateSemaphoreW) K(CreateSemaphoreExW) K(ReleaseSemaphore)
    K(InitializeCriticalSection) K(InitializeCriticalSectionAndSpinCount) K(InitializeCriticalSectionEx)
    K(DeleteCriticalSection) K(EnterCriticalSection) K(TryEnterCriticalSection) K(LeaveCriticalSection)
    K(InitializeSRWLock) K(AcquireSRWLockExclusive) K(ReleaseSRWLockExclusive) K(AcquireSRWLockShared) K(ReleaseSRWLockShared)
    K(TryAcquireSRWLockExclusive) K(TryAcquireSRWLockShared)
    K(InitializeConditionVariable) K(WakeConditionVariable) K(WakeAllConditionVariable)
    K(SleepConditionVariableCS) K(SleepConditionVariableSRW)
    K(InitOnceExecuteOnce) K(InitializeSListHead) K(InterlockedPushEntrySList) K(InterlockedFlushSList)
#undef K
    { NULL, NULL, NULL }
};
