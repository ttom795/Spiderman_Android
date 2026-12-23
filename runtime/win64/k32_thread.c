/* Threads, thread pool, waitable timers, last error, logging, process exit.
 *
 * Every thread that runs guest code gets a K32Thread record (made on first
 * use for threads k32 didn't create, e.g. the main thread). Threads k32
 * creates call k32_thread_attach first (the CORE thread sets up the TEB and
 * guest stack there) and k32_thread_detach last. ExitThread unwinds to the
 * thread's entry with longjmp (the recompiled code is plain C). */
#define K32_INTERNAL
#include "k32.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <errno.h>
#include <time.h>
#include <setjmp.h>
#include <sched.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <sys/resource.h>
#ifdef __ANDROID__
#include <android/log.h>
#endif

void     (*k32_thread_attach)(size_t) = NULL;
void     (*k32_thread_detach)(void) = NULL;
uint64_t (*k32_guest_call)(uint64_t, int, const uint64_t *) = NULL;
void    *(*k32_local_alloc)(size_t) = malloc;
void     (*k32_exit)(int) = NULL;

/* ------------------------------------------------------------ guest calls */
uint64_t k32_call(uint64_t fn, int n, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
    if (k32_guest_call) { uint64_t a[4] = { a0, a1, a2, a3 }; return k32_guest_call(fn, n, a); }
    return ((uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t))(uintptr_t)fn)(a0, a1, a2, a3);
}

/* ---------------------------------------------------------------- logging */
static FILE *g_log; static pthread_mutex_t g_log_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_t0;
void w64_log(const char *fmt, ...) {
    char buf[2048]; va_list a; va_start(a, fmt); vsnprintf(buf, sizeof buf, fmt, a); va_end(a);
    uint64_t ms = (k32_now_100ns() - g_t0) / 10000;
    pthread_mutex_lock(&g_log_lock);
    FILE *f = g_log ? g_log : stderr;
    fprintf(f, "[%5llu.%03llu] %s\n", (unsigned long long)(ms / 1000), (unsigned long long)(ms % 1000), buf);
    fflush(f);
    pthread_mutex_unlock(&g_log_lock);
#ifdef __ANDROID__
    __android_log_print(ANDROID_LOG_INFO, "spiderman", "%s", buf);
#endif
}

/* ------------------------------------------------------------ thread records */
static __thread K32Thread *t_self;
static __thread DWORD t_last_error;
static __thread jmp_buf *t_exit_jmp;
static _Atomic uint32_t g_next_tid = 0x1000;
static pthread_mutex_t g_thr_lock = PTHREAD_MUTEX_INITIALIZER;
static K32Thread **g_threads; static int g_nthreads, g_capthreads;

static K32Thread *thread_record(void) {
    K32Thread *t = calloc(1, sizeof *t);
    t->tid = atomic_fetch_add(&g_next_tid, 4);
    t->waiter = calloc(1, sizeof *t->waiter);
    pthread_condattr_t ca; pthread_condattr_init(&ca); pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&t->waiter->cv, &ca); pthread_cond_init(&t->resume_cv, NULL);
    pthread_condattr_destroy(&ca);
    t->waiter->thread = t;
    t->affinity = ~0ull;
    t->obj = k32_obj_new(OT_THREAD); t->obj->thread = t; t->obj->refs = 1;   /* the running thread's own reference */
    pthread_mutex_lock(&g_thr_lock);
    if (g_nthreads == g_capthreads) { g_capthreads = g_capthreads ? g_capthreads * 2 : 64; g_threads = realloc(g_threads, g_capthreads * sizeof *g_threads); }
    g_threads[g_nthreads++] = t;
    pthread_mutex_unlock(&g_thr_lock);
    return t;
}
K32Thread *k32_self(void) {
    if (!t_self) { t_self = thread_record(); t_self->pt = pthread_self(); t_self->host_tid = (pid_t)syscall(SYS_gettid); }
    return t_self;
}
DWORD k32_current_tid(void) { return k32_self()->tid; }
DWORD *k32_last_error_slot(void) { return &t_last_error; }
void w64_set_last_error(DWORD e) { t_last_error = e; }
DWORD w64_GetLastError(void) { return t_last_error; }
void w64_SetLastError(DWORD e) { t_last_error = e; }
static K32Thread *thread_by_tid(DWORD tid) {
    K32Thread *r = NULL;
    pthread_mutex_lock(&g_thr_lock);
    for (int i = 0; i < g_nthreads; i++) if (g_threads[i]->tid == tid) { r = g_threads[i]; break; }
    pthread_mutex_unlock(&g_thr_lock);
    return r;
}

/* ------------------------------------------------------------- CreateThread */
static void thread_finish(K32Thread *t, DWORD code) {
    pthread_mutex_lock(&g_k32_lock);
    t->exit_code = code; t->exited = 1;
    k32_obj_wake(t->obj);
    k32_obj_unref(t->obj);                                          /* the thread's own reference */
    pthread_mutex_unlock(&g_k32_lock);
}
static void *thread_main(void *arg) {
    K32Thread *t = arg;
    t_self = t; t->host_tid = (pid_t)syscall(SYS_gettid);
    { void rt64_prof_thread(void) __attribute__((weak)); if (rt64_prof_thread) rt64_prof_thread(); }
    pthread_mutex_lock(&g_k32_lock);
    while (t->suspend > 0) pthread_cond_wait(&t->resume_cv, &g_k32_lock);
    pthread_mutex_unlock(&g_k32_lock);
    if (k32_thread_attach) k32_thread_attach(t->stack);
    DWORD code = 0;
    jmp_buf jb; t_exit_jmp = &jb;
    if (setjmp(jb) == 0) code = (DWORD)k32_call(t->start, 1, t->param, 0, 0, 0);
    else code = t->exit_code;
    t_exit_jmp = NULL;
    k32_run_apcs(t);
    if (k32_thread_detach) k32_thread_detach();
    thread_finish(t, code);
    return NULL;
}
/* Host stack for a thread running recompiled code: the C frames are larger than
 * the game's own, so give at least 8 MB (virtual; only touched pages cost RAM). */
static size_t host_stack_for(size_t guest) { size_t s = guest * 2; return s < (8u << 20) ? (8u << 20) : s; }
HANDLE w64_CreateThread(void *sa, size_t stack, uint64_t start, void *param, DWORD flags, DWORD *tid) {
    (void)sa;
    K32Thread *t = thread_record();
    t->start = start; t->param = (uint64_t)(uintptr_t)param;
    t->stack = (flags & 0x10000) ? stack : stack;                   /* STACK_SIZE_PARAM_IS_A_RESERVATION: same either way */
    if (flags & 4) t->suspend = 1;                                  /* CREATE_SUSPENDED */
    HANDLE h = k32_handle_new(t->obj);
    pthread_attr_t at; pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, host_stack_for(stack));
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    int r = pthread_create(&t->pt, &at, thread_main, t);
    pthread_attr_destroy(&at);
    if (r) { w64_log("CreateThread: pthread_create failed (%d)", r); w64_CloseHandle(h); K32_ERR(ERROR_NOT_ENOUGH_MEMORY); return NULL; }
    if (tid) *tid = t->tid;
    return h;
}
DWORD w64_ResumeThread(HANDLE h) {
    K32Obj *o = k32_handle_get(h);
    if (!o || o->type != OT_THREAD) { K32_ERR(ERROR_INVALID_HANDLE); return (DWORD)-1; }
    pthread_mutex_lock(&g_k32_lock);
    DWORD prev = (DWORD)o->thread->suspend;
    if (o->thread->suspend > 0 && --o->thread->suspend == 0) pthread_cond_broadcast(&o->thread->resume_cv);
    pthread_mutex_unlock(&g_k32_lock);
    return prev;
}
void w64_ExitThread(DWORD code) {
    K32Thread *t = k32_self();
    t->exit_code = code;
    if (t_exit_jmp) longjmp(*t_exit_jmp, 1);
    /* a thread k32 didn't create (main thread): finish it here */
    k32_run_apcs(t);
    if (k32_thread_detach) k32_thread_detach();
    thread_finish(t, code);
    pthread_exit(NULL);
}
void w64_FreeLibraryAndExitThread(HMODULE m, DWORD code) { (void)m; w64_ExitThread(code); }
HANDLE w64_GetCurrentThread(void) { return (HANDLE)(intptr_t)-2; }
DWORD w64_GetCurrentThreadId(void) { return k32_current_tid(); }
HANDLE w64_GetCurrentProcess(void) { return (HANDLE)(intptr_t)-1; }
DWORD w64_GetCurrentProcessId(void) { return (DWORD)getpid(); }
DWORD w64_GetThreadId(HANDLE h) { K32Obj *o = k32_handle_get(h); return o && o->type == OT_THREAD ? o->thread->tid : 0; }
DWORD w64_GetProcessId(HANDLE h) { K32Obj *o = k32_handle_get(h); return o && o->type == OT_PROCESS ? (DWORD)getpid() : 0; }
HANDLE w64_OpenThread(DWORD access, BOOL inherit, DWORD tid) {
    (void)access; (void)inherit;
    K32Thread *t = thread_by_tid(tid);
    if (!t || t->exited) { K32_ERR(ERROR_INVALID_PARAMETER); return NULL; }
    return k32_handle_new(t->obj);
}
BOOL w64_GetExitCodeThread(HANDLE h, DWORD *code) {
    K32Obj *o = k32_handle_get(h);
    if (!o || o->type != OT_THREAD) { K32_ERR(ERROR_INVALID_HANDLE); return FALSE; }
    if (code) *code = o->thread->exited ? o->thread->exit_code : STILL_ACTIVE;
    return TRUE;
}
BOOL w64_GetExitCodeProcess(HANDLE h, DWORD *code) { (void)h; if (code) *code = STILL_ACTIVE; return TRUE; }
/* Priorities: kept for GetThreadPriority, and applied as a nice value where
 * Android allows it (raising priority usually isn't allowed; errors ignored). */
BOOL w64_SetThreadPriority(HANDLE h, int prio) {
    K32Obj *o = k32_handle_get(h);
    if (!o || o->type != OT_THREAD) { K32_ERR(ERROR_INVALID_HANDLE); return FALSE; }
    o->thread->priority = prio;
    int nice = prio >= 15 ? -8 : prio <= -15 ? 10 : -prio * 2;          /* TIME_CRITICAL / IDLE / -2..2 */
    if (o->thread->host_tid) setpriority(PRIO_PROCESS, (id_t)o->thread->host_tid, nice);
    return TRUE;
}
int w64_GetThreadPriority(HANDLE h) { K32Obj *o = k32_handle_get(h); return o && o->type == OT_THREAD ? o->thread->priority : 0x7FFFFFFF; }
/* Affinity: recorded, not applied by default. The Android scheduler places
 * threads on big/little cores better than a PC game's fixed core map does;
 * K32_HONOR_AFFINITY=1 applies masks (bit i = CPU i). */
uint64_t w64_SetThreadAffinityMask(HANDLE h, uint64_t mask) {
    K32Obj *o = k32_handle_get(h);
    if (!o || o->type != OT_THREAD || !mask) { K32_ERR(ERROR_INVALID_PARAMETER); return 0; }
    uint64_t prev = o->thread->affinity; o->thread->affinity = mask;
    const char *e = getenv("K32_HONOR_AFFINITY");
    if (e && *e == '1' && o->thread->host_tid) {
        cpu_set_t cs; CPU_ZERO(&cs);
        for (int i = 0; i < 64 && i < CPU_SETSIZE; i++) if (mask >> i & 1) CPU_SET(i, &cs);
        sched_setaffinity(o->thread->host_tid, sizeof cs, &cs);
    }
    uint64_t all = k32_ncpu() >= 64 ? ~0ull : ((1ull << k32_ncpu()) - 1);
    return prev & all;
}
BOOL w64_GetProcessAffinityMask(HANDLE h, uint64_t *pm, uint64_t *sm) {
    (void)h; uint64_t all = k32_ncpu() >= 64 ? ~0ull : ((1ull << k32_ncpu()) - 1);
    if (pm) *pm = all; if (sm) *sm = all; return TRUE;
}
BOOL w64_SetProcessAffinityMask(HANDLE h, uint64_t m) { (void)h; (void)m; return TRUE; }
/* Thread contexts belong to the recompiled CPU state (CORE); crash handlers and
 * profilers are the only users, so these report "not supported". */
BOOL w64_GetThreadContext(HANDLE h, void *ctx) { (void)h; (void)ctx; K32_ERR(50); return FALSE; }
BOOL w64_SetThreadContext(HANDLE h, const void *ctx) { (void)h; (void)ctx; K32_ERR(50); return FALSE; }

uint64_t rt64_wait_t0(void); void rt64_wait_done(uint64_t t0, int kind);   /* core/threads.c: main-thread wait log */
void w64_Sleep(DWORD ms) {
    if (ms == 0) { sched_yield(); return; }
    uint64_t t0 = rt64_wait_t0();
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    while (nanosleep(&ts, &ts) && errno == EINTR) {}
    rt64_wait_done(t0, 2);
}
DWORD w64_SleepEx(DWORD ms, BOOL alertable) {
    if (!alertable) { w64_Sleep(ms); return 0; }
    K32Thread *t = k32_self();
    if (k32_run_apcs(t)) return WAIT_IO_COMPLETION;
    /* wait on nothing but APCs: a private never-signaled event */
    K32Obj *ev = k32_obj_new(OT_EVENT); ev->refs = 1;
    DWORD r = k32_wait(1, &ev, 0, ms, 1);
    pthread_mutex_lock(&g_k32_lock); k32_obj_unref(ev); pthread_mutex_unlock(&g_k32_lock);
    return r == WAIT_IO_COMPLETION ? WAIT_IO_COMPLETION : 0;
}
BOOL w64_SwitchToThread(void) { sched_yield(); return TRUE; }

/* ------------------------------------------------------------ process exit */
static void do_exit(int code) {
    w64_log("process exit (%d)", code);
    if (k32_exit) k32_exit(code);
    pthread_mutex_lock(&g_log_lock); if (g_log) fflush(g_log); pthread_mutex_unlock(&g_log_lock);
    _exit(code);
}
void w64_ExitProcess(DWORD code) { do_exit((int)code); }
BOOL w64_TerminateProcess(HANDLE h, DWORD code) {
    if ((intptr_t)h == -1 || w64_GetProcessId(h) == (DWORD)getpid()) do_exit((int)code);
    K32_ERR(ERROR_ACCESS_DENIED); return FALSE;
}
BOOL w64_CreateProcessA(LPCSTR app, char *cmd, void *pa, void *ta, BOOL inh, DWORD fl, void *env, LPCSTR dir, void *si, void *pi) {
    (void)pa; (void)ta; (void)inh; (void)fl; (void)env; (void)dir; (void)si; (void)pi;
    w64_log("CreateProcessA refused: %s %s", app ? app : "", cmd ? cmd : ""); K32_ERR(ERROR_ACCESS_DENIED); return FALSE;
}

/* -------------------------------------------------------- timer service
 * One thread fires waitable timers and thread-pool timers in due order. */
typedef struct TpTimer TpTimer;
static K32Obj **g_timers; static int g_ntimers, g_captimers;    /* armed waitable timers (lock held) */
static TpTimer **g_tptimers; static int g_ntpt, g_captpt;      /* armed tp timers */
static pthread_cond_t g_svc_cv; static int g_svc_started;
static void tp_enqueue(uint64_t cb, int kind, void *obj, uint64_t ctx, uint64_t extra, int *pending);

struct TpTimer { uint64_t cb, ctx; uint64_t due, period; int armed, running, closing; };

void k32_timer_arm(K32Obj *t) {
    int found = 0;
    for (int i = 0; i < g_ntimers; i++) if (g_timers[i] == t) found = 1;
    if (!found) {
        if (g_ntimers == g_captimers) { g_captimers = g_captimers ? g_captimers * 2 : 16; g_timers = realloc(g_timers, g_captimers * sizeof *g_timers); }
        g_timers[g_ntimers++] = t; k32_obj_ref(t);
    }
    pthread_cond_signal(&g_svc_cv);
}
static void *timer_service(void *arg) {
    (void)arg;
    pthread_mutex_lock(&g_k32_lock);
    for (;;) {
        uint64_t now = k32_now_100ns(), next = UINT64_MAX;
        for (int i = 0; i < g_ntimers; i++) {
            K32Obj *t = g_timers[i];
            if (!t->armed) { g_timers[i--] = g_timers[--g_ntimers]; k32_obj_unref(t); continue; }
            if (now >= t->due) {
                t->signaled = 1; k32_obj_wake(t);
                if (t->apc && t->apc_thread) {
                    uint64_t ft = k32_filetime_from_unix(time(NULL), 0);
                    k32_queue_apc(t->apc_thread, t->apc, 3, t->apc_arg, (uint32_t)ft, ft >> 32);
                }
                if (t->period) { while (t->due <= now) t->due += t->period; }
                else { t->armed = 0; g_timers[i--] = g_timers[--g_ntimers]; k32_obj_unref(t); continue; }
            }
            if (t->due < next) next = t->due;
        }
        for (int i = 0; i < g_ntpt; i++) {
            TpTimer *t = g_tptimers[i];
            if (!t->armed) { g_tptimers[i--] = g_tptimers[--g_ntpt]; continue; }
            if (now >= t->due) {
                tp_enqueue(t->cb, 2, t, t->ctx, 0, &t->running);
                if (t->period) { while (t->due <= now) t->due += t->period; }
                else { t->armed = 0; g_tptimers[i--] = g_tptimers[--g_ntpt]; continue; }
            }
            if (t->due < next) next = t->due;
        }
        if (next == UINT64_MAX) pthread_cond_wait(&g_svc_cv, &g_k32_lock);
        else {
            struct timespec ts; uint64_t ns = (next - now) * 100;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            ts.tv_sec += ns / 1000000000ull; ts.tv_nsec += (long)(ns % 1000000000ull);
            if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
            pthread_cond_timedwait(&g_svc_cv, &g_k32_lock, &ts);
        }
    }
    return NULL;
}
static void tp_start(void);
void k32_service_start(void) {
    if (g_svc_started) return;
    g_svc_started = 1;
    pthread_condattr_t ca; pthread_condattr_init(&ca); pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&g_svc_cv, &ca); pthread_condattr_destroy(&ca);
    pthread_t th; pthread_create(&th, NULL, timer_service, NULL); pthread_detach(th);
    tp_start();
}
/* Windows due times: negative = relative in 100 ns, positive = absolute FILETIME, 0 = now. */
static uint64_t due_from(int64_t v) {
    uint64_t now = k32_now_100ns();
    if (v < 0) return now + (uint64_t)(-v);
    if (v == 0) return now;
    struct timespec rt; clock_gettime(CLOCK_REALTIME, &rt);
    uint64_t ft_now = k32_filetime_from_unix(rt.tv_sec, rt.tv_nsec);
    return (uint64_t)v > ft_now ? now + ((uint64_t)v - ft_now) : now;
}
HANDLE w64_CreateWaitableTimerW(void *sa, BOOL manual, LPCWSTR name) {
    (void)sa; (void)name;
    K32Obj *o = k32_obj_new(OT_TIMER); o->manual = manual ? 1 : 0;
    return k32_handle_new(o);
}
BOOL w64_SetWaitableTimer(HANDLE h, const int64_t *due, LONG period, uint64_t apc, void *arg, BOOL resume) {
    (void)resume;
    K32Obj *o = k32_handle_get(h);
    if (!o || o->type != OT_TIMER || !due) { K32_ERR(ERROR_INVALID_HANDLE); return FALSE; }
    K32Thread *self = k32_self();
    pthread_mutex_lock(&g_k32_lock);
    o->due = due_from(*due); o->period = period > 0 ? (uint64_t)period * 10000 : 0;
    o->signaled = 0; o->armed = 1; o->apc = apc; o->apc_arg = (uint64_t)(uintptr_t)arg; o->apc_thread = apc ? self : NULL;
    k32_service_start();
    k32_timer_arm(o);
    pthread_mutex_unlock(&g_k32_lock);
    return TRUE;
}
BOOL w64_CancelWaitableTimer(HANDLE h) {
    K32Obj *o = k32_handle_get(h);
    if (!o || o->type != OT_TIMER) { K32_ERR(ERROR_INVALID_HANDLE); return FALSE; }
    pthread_mutex_lock(&g_k32_lock); o->armed = 0; pthread_cond_signal(&g_svc_cv); pthread_mutex_unlock(&g_k32_lock);
    return TRUE;
}

/* ---------------------------------------------------------- thread pool
 * One pool of workers (one per CPU, at least 2) runs every work item, simple
 * callback, timer and wait callback, whatever pool the game names. */
typedef struct TpItem { struct TpItem *next; uint64_t cb; int kind; void *obj; uint64_t ctx, extra; int *pending; } TpItem;
typedef struct { uint64_t cb, ctx; int pending, closing; } TpWork;
typedef struct { uint64_t cb, ctx; int running, closing; HANDLE target; K32Obj *cancel; uint64_t gen; } TpWait;
static TpItem *g_tp_head, *g_tp_tail;
static pthread_cond_t g_tp_cv = PTHREAD_COND_INITIALIZER, g_tp_done_cv = PTHREAD_COND_INITIALIZER;
static int g_tp_started;
/* kind: 0 work (obj = TpWork), 1 simple, 2 timer, 3 wait (extra = result) */
static void tp_enqueue(uint64_t cb, int kind, void *obj, uint64_t ctx, uint64_t extra, int *pending) {
    TpItem *it = calloc(1, sizeof *it);
    it->cb = cb; it->kind = kind; it->obj = obj; it->ctx = ctx; it->extra = extra; it->pending = pending;
    if (pending) (*pending)++;
    if (g_tp_tail) g_tp_tail->next = it; else g_tp_head = it;
    g_tp_tail = it;
    pthread_cond_signal(&g_tp_cv);
}
static void *tp_worker(void *arg) {
    (void)arg;
    { void rt64_prof_thread(void) __attribute__((weak)); if (rt64_prof_thread) rt64_prof_thread(); }
    k32_self();
    if (k32_thread_attach) k32_thread_attach(0);
    pthread_mutex_lock(&g_k32_lock);
    for (;;) {
        while (!g_tp_head) pthread_cond_wait(&g_tp_cv, &g_k32_lock);
        TpItem *it = g_tp_head; g_tp_head = it->next; if (!g_tp_head) g_tp_tail = NULL;
        pthread_mutex_unlock(&g_k32_lock);
        uint64_t inst = (uint64_t)(uintptr_t)it;                     /* PTP_CALLBACK_INSTANCE: unique per call */
        switch (it->kind) {
        case 0: k32_call(it->cb, 3, inst, it->ctx, (uint64_t)(uintptr_t)it->obj, 0); break;
        case 1: k32_call(it->cb, 2, inst, it->ctx, 0, 0); break;
        case 2: k32_call(it->cb, 3, inst, it->ctx, (uint64_t)(uintptr_t)it->obj, 0); break;
        case 3: k32_call(it->cb, 4, inst, it->ctx, (uint64_t)(uintptr_t)it->obj, it->extra); break;
        }
        pthread_mutex_lock(&g_k32_lock);
        if (it->pending) { (*it->pending)--; pthread_cond_broadcast(&g_tp_done_cv); }
        free(it);
    }
    return NULL;
}
static void tp_start(void) {
    if (g_tp_started) return;
    g_tp_started = 1;
    int n = (int)k32_ncpu(); if (n < 2) n = 2;
    for (int i = 0; i < n; i++) {
        pthread_t th; pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, 8u << 20);
        pthread_create(&th, &at, tp_worker, NULL); pthread_detach(th); pthread_attr_destroy(&at);
    }
}
static void tp_ensure(void) { pthread_mutex_lock(&g_k32_lock); k32_service_start(); pthread_mutex_unlock(&g_k32_lock); }

void *w64_CreateThreadpool(void *res) { (void)res; tp_ensure(); static int pool_token; return &pool_token; }
void w64_SetThreadpoolThreadMaximum(void *pool, DWORD n) { (void)pool; (void)n; }
void w64_CloseThreadpool(void *pool) { (void)pool; }
void w64_FreeLibraryWhenCallbackReturns(void *inst, HMODULE m) { (void)inst; (void)m; }
BOOL w64_TrySubmitThreadpoolCallback(uint64_t cb, void *ctx, void *env) {
    (void)env; tp_ensure();
    pthread_mutex_lock(&g_k32_lock); tp_enqueue(cb, 1, NULL, (uint64_t)(uintptr_t)ctx, 0, NULL); pthread_mutex_unlock(&g_k32_lock);
    return TRUE;
}
void *w64_CreateThreadpoolWork(uint64_t cb, void *ctx, void *env) {
    (void)env; tp_ensure();
    TpWork *w = calloc(1, sizeof *w); w->cb = cb; w->ctx = (uint64_t)(uintptr_t)ctx; return w;
}
void w64_SubmitThreadpoolWork(TpWork *w) {
    pthread_mutex_lock(&g_k32_lock); tp_enqueue(w->cb, 0, w, w->ctx, 0, &w->pending); pthread_mutex_unlock(&g_k32_lock);
}
void w64_CloseThreadpoolWork(TpWork *w) {
    /* freed once its queued callbacks have run (Windows releases it then too) */
    pthread_mutex_lock(&g_k32_lock);
    while (w->pending) pthread_cond_wait(&g_tp_done_cv, &g_k32_lock);
    pthread_mutex_unlock(&g_k32_lock);
    free(w);
}
TpTimer *w64_CreateThreadpoolTimer(uint64_t cb, void *ctx, void *env) {
    (void)env; tp_ensure();
    TpTimer *t = calloc(1, sizeof *t); t->cb = cb; t->ctx = (uint64_t)(uintptr_t)ctx; return t;
}
void w64_SetThreadpoolTimer(TpTimer *t, const int64_t *due, DWORD period, DWORD window) {
    (void)window;
    pthread_mutex_lock(&g_k32_lock);
    if (!due) t->armed = 0;
    else {
        t->due = due_from(*due); t->period = (uint64_t)period * 10000;
        if (!t->armed) {
            if (g_ntpt == g_captpt) { g_captpt = g_captpt ? g_captpt * 2 : 16; g_tptimers = realloc(g_tptimers, g_captpt * sizeof *g_tptimers); }
            int in = 0; for (int i = 0; i < g_ntpt; i++) in |= g_tptimers[i] == t;
            if (!in) g_tptimers[g_ntpt++] = t;
        }
        t->armed = 1;
    }
    pthread_cond_signal(&g_svc_cv);
    pthread_mutex_unlock(&g_k32_lock);
}
void w64_WaitForThreadpoolTimerCallbacks(TpTimer *t, BOOL cancel) {
    pthread_mutex_lock(&g_k32_lock);
    if (cancel) t->armed = 0;
    while (t->running) pthread_cond_wait(&g_tp_done_cv, &g_k32_lock);
    pthread_mutex_unlock(&g_k32_lock);
}
void w64_CloseThreadpoolTimer(TpTimer *t) {
    w64_WaitForThreadpoolTimerCallbacks(t, TRUE);
    pthread_mutex_lock(&g_k32_lock);
    for (int i = 0; i < g_ntpt; i++) if (g_tptimers[i] == t) { g_tptimers[i] = g_tptimers[--g_ntpt]; break; }
    pthread_mutex_unlock(&g_k32_lock);
    free(t);
}
/* Thread-pool waits: a small helper thread per armed wait waits on the
 * object and a cancel event, then queues the callback. */
typedef struct { TpWait *w; K32Obj *obj; K32Obj *cancel; DWORD ms; uint64_t gen; } WaitJob;
static void *tp_wait_thread(void *arg) {
    WaitJob *j = arg;
    K32Obj *objs[2] = { j->obj, j->cancel };
    DWORD r = k32_wait(2, objs, 0, j->ms, 0);
    pthread_mutex_lock(&g_k32_lock);
    if (r != WAIT_OBJECT_0 + 1 && j->w->gen == j->gen && !j->w->closing)
        tp_enqueue(j->w->cb, 3, j->w, j->w->ctx, r == WAIT_OBJECT_0 ? 0 : WAIT_TIMEOUT, &j->w->running);
    j->w->running--;                                                /* the helper itself */
    pthread_cond_broadcast(&g_tp_done_cv);
    k32_obj_unref(j->obj); k32_obj_unref(j->cancel);
    pthread_mutex_unlock(&g_k32_lock);
    free(j);
    return NULL;
}
TpWait *w64_CreateThreadpoolWait(uint64_t cb, void *ctx, void *env) {
    (void)env; tp_ensure();
    TpWait *w = calloc(1, sizeof *w); w->cb = cb; w->ctx = (uint64_t)(uintptr_t)ctx; return w;
}
static void tp_wait_cancel_locked(TpWait *w) {
    w->gen++;
    if (w->cancel) { w->cancel->signaled = 1; k32_obj_wake(w->cancel); k32_obj_unref(w->cancel); w->cancel = NULL; }
}
void w64_SetThreadpoolWait(TpWait *w, HANDLE h, const int64_t *timeout) {
    pthread_mutex_lock(&g_k32_lock);
    tp_wait_cancel_locked(w);
    pthread_mutex_unlock(&g_k32_lock);
    if (!h) return;
    K32Obj *o = k32_handle_get(h);
    if (!o) return;
    DWORD ms = INFINITE;
    if (timeout) { uint64_t due = due_from(*timeout), now = k32_now_100ns(); ms = due > now ? (DWORD)((due - now) / 10000) : 0; }
    WaitJob *j = calloc(1, sizeof *j);
    pthread_mutex_lock(&g_k32_lock);
    w->cancel = k32_obj_new(OT_EVENT); w->cancel->manual = 1; w->cancel->refs = 1;
    j->w = w; j->obj = o; j->cancel = w->cancel; j->ms = ms; j->gen = w->gen;
    k32_obj_ref(o); k32_obj_ref(w->cancel); w->running++;
    pthread_mutex_unlock(&g_k32_lock);
    pthread_t th; pthread_create(&th, NULL, tp_wait_thread, j); pthread_detach(th);
}
void w64_CloseThreadpoolWait(TpWait *w) {
    pthread_mutex_lock(&g_k32_lock);
    w->closing = 1; tp_wait_cancel_locked(w);
    while (w->running) pthread_cond_wait(&g_tp_done_cv, &g_k32_lock);
    pthread_mutex_unlock(&g_k32_lock);
    free(w);
}

/* ---------------------------------------------------------------- init */
extern void k32_sync_init(void), k32_file_init(const char *, const char *), k32_sys_init(void);
void k32_init(const char *game_dir, const char *save_dir, const char *log_path) {
    g_t0 = k32_now_100ns();
    if (log_path && *log_path) g_log = fopen(log_path, "a");
    k32_sync_init();
    k32_self();
    k32_sys_init();
    k32_file_init(game_dir, save_dir);
    w64_log("k32: game %s, save %s, %u CPUs", game_dir, save_dir, k32_ncpu());
}

const W64Shim w64_k32_thread_shims[] = {
#define K(n) W64_SHIM("KERNEL32.dll", n),
    K(GetLastError) K(SetLastError)
    K(CreateThread) K(ResumeThread) K(ExitThread) K(FreeLibraryAndExitThread)
    K(GetCurrentThread) K(GetCurrentThreadId) K(GetCurrentProcess) K(GetCurrentProcessId)
    K(GetThreadId) K(GetProcessId) K(OpenThread) K(GetExitCodeThread) K(GetExitCodeProcess)
    K(SetThreadPriority) K(GetThreadPriority) K(SetThreadAffinityMask) K(GetProcessAffinityMask) K(SetProcessAffinityMask)
    K(GetThreadContext) K(SetThreadContext)
    K(Sleep) K(SleepEx) K(SwitchToThread)
    K(ExitProcess) K(TerminateProcess) K(CreateProcessA)
    K(CreateWaitableTimerW) K(SetWaitableTimer) K(CancelWaitableTimer)
    K(CreateThreadpool) K(SetThreadpoolThreadMaximum) K(CloseThreadpool) K(FreeLibraryWhenCallbackReturns)
    K(TrySubmitThreadpoolCallback) K(CreateThreadpoolWork) K(SubmitThreadpoolWork) K(CloseThreadpoolWork)
    K(CreateThreadpoolTimer) K(SetThreadpoolTimer) K(WaitForThreadpoolTimerCallbacks) K(CloseThreadpoolTimer)
    K(CreateThreadpoolWait) K(SetThreadpoolWait) K(CloseThreadpoolWait)
#undef K
    { NULL, NULL, NULL }
};
