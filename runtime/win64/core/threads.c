/* Process and thread environment: PEB, per-thread TEB (gs base), guest stack
 * and static TLS block, TLS/FLS slots, last error, and calls from the host
 * into guest code (rt64_call_guest). CreateThread itself belongs to the
 * kernel32 threads module: it starts a host thread that calls
 * rt64_thread_attach() and then rt64_call_guest(start, 1, &param). */
#include "core_int.h"
#include <sys/mman.h>
#include <unistd.h>

uint8_t *rt64_peb;
uint32_t rt64_ncpu = 4;
static __thread RtThread *t_cur;
static uint32_t g_next_tid = 0x1000;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
#define PID 0x1234u

/* TLS slots: 64 in the TEB + 1024 expansion; FLS: 128 */
#define TLS_MIN 64
#define TLS_MAX (64 + 1024)
#define FLS_MAX 128
static uint8_t g_tls_used[TLS_MAX];
static uint8_t g_fls_used[FLS_MAX]; static uint64_t g_fls_cb[FLS_MAX];

size_t rt64_wlen(const WCHAR *w) { size_t n = 0; if (w) while (w[n]) n++; return n; }
void rt64_w2a(const WCHAR *w, char *out, size_t n) {
    size_t k = 0;
    for (; w && *w && k + 4 < n; w++) {
        unsigned c = *w;
        if (c < 0x80) out[k++] = (char)c;
        else if (c < 0x800) { out[k++] = (char)(0xC0 | c >> 6); out[k++] = (char)(0x80 | (c & 63)); }
        else { out[k++] = (char)(0xE0 | c >> 12); out[k++] = (char)(0x80 | (c >> 6 & 63)); out[k++] = (char)(0x80 | (c & 63)); }
    }
    if (n) out[k] = 0;
}
size_t rt64_a2w(const char *s, WCHAR *out, size_t n) {
    size_t k = 0; const unsigned char *p = (const unsigned char *)s;
    while (*p && k + 1 < n) {
        unsigned c = *p++;
        if (c >= 0xE0 && p[0] && p[1]) { c = (c & 15) << 12 | (p[0] & 63) << 6 | (p[1] & 63); p += 2; }
        else if (c >= 0xC0 && p[0]) { c = (c & 31) << 6 | (p[0] & 63); p++; }
        out[k++] = (WCHAR)c;
    }
    if (n) out[k] = 0;
    return k;
}

/* UNICODE_STRING { u16 Length, u16 MaximumLength, u32 pad, WCHAR *Buffer } */
static void ustr(uint8_t *at, const char *s, uint8_t **pool) {
    WCHAR *w = (WCHAR *)*pool; size_t n = rt64_a2w(s, w, 512);
    *(uint16_t *)at = (uint16_t)(n * 2); *(uint16_t *)(at + 2) = (uint16_t)(n * 2 + 2);
    *(uint64_t *)(at + 8) = (uint64_t)(uintptr_t)w;
    *pool += (n + 1) * 2 + 15; *pool = (uint8_t *)(((uintptr_t)*pool) & ~(uintptr_t)15);
}

void rt64_process_init(void) {
    if (rt64_peb) return;
    long n = sysconf(_SC_NPROCESSORS_ONLN); if (n > 0 && n <= 64) rt64_ncpu = (uint32_t)n;
    uint8_t *m = rt64_mmap(0x4000);
    rt64_peb = m;
    uint8_t *ldr = m + 0x1000, *pp = m + 0x1400, *pool = m + 0x2000;
    m[0x02] = 0;                                                   /* BeingDebugged */
    *(uint64_t *)(m + 0x10) = rt64_image.base;                     /* ImageBaseAddress */
    *(uint64_t *)(m + 0x18) = (uint64_t)(uintptr_t)ldr;            /* Ldr */
    *(uint64_t *)(m + 0x20) = (uint64_t)(uintptr_t)pp;             /* ProcessParameters */
    *(uint64_t *)(m + 0x30) = (uint64_t)(uintptr_t)rt64_process_heap();
    *(uint32_t *)(m + 0xB8) = rt64_ncpu;                           /* NumberOfProcessors */
    *(uint32_t *)(m + 0x118) = 10; *(uint32_t *)(m + 0x11C) = 0;   /* OSMajor/MinorVersion */
    *(uint16_t *)(m + 0x120) = 19045; *(uint32_t *)(m + 0x124) = 2; /* OSBuildNumber, VER_PLATFORM_WIN32_NT */
    /* PEB_LDR_DATA: Length, Initialized, then three empty circular lists */
    *(uint32_t *)ldr = 0x58; ldr[4] = 1;
    for (int k = 0; k < 3; k++) { uint64_t l = (uint64_t)(uintptr_t)(ldr + 0x10 + 16 * k); *(uint64_t *)(ldr + 0x10 + 16 * k) = l; *(uint64_t *)(ldr + 0x18 + 16 * k) = l; }
    /* RTL_USER_PROCESS_PARAMETERS: CurrentDirectory.DosPath 0x38, ImagePathName 0x60, CommandLine 0x70 */
    *(uint32_t *)pp = 0x440; *(uint32_t *)(pp + 4) = 0x440; *(uint32_t *)(pp + 8) = 1;   /* normalized */
    ustr(pp + 0x38, RT64_GUEST_GAME_DIR "\\", &pool);
    ustr(pp + 0x60, RT64_GUEST_EXE_PATH, &pool);
    ustr(pp + 0x70, "\"" RT64_GUEST_EXE_PATH "\" -nolauncher", &pool);
}

RtThread *rt64_thread_current(void) { return t_cur; }

RtThread *rt64_thread_attach(size_t stack_size) {
    /* CreateThread's size is the stack's initial commit on Windows; the reservation is the exe's
     * SizeOfStackReserve (1 MB) unless larger. A thread that asked for a small stack used to get
     * exactly that, overflowed, and wrote into the next mapping down (another thread's RtThread and
     * the top of its TEB: log f07c9f42, FlsGetValue reading a garbage FlsData at TEB+0x17C8).
     * So: at least 1 MB, and a 64 KB no-access guard below it, so an overflow faults right there. */
    if (stack_size < (1u << 20)) stack_size = 1u << 20;
    stack_size = (stack_size + 0xFFFF) & ~(size_t)0xFFFF;
    RtThread *t = rt64_mmap(sizeof(RtThread));
    memset(t, 0, sizeof *t);
    t->teb = rt64_mmap(TEB_SIZE);
    const size_t guard = 64u << 10;
    uint8_t *sm = rt64_mmap(stack_size + guard);
    if (sm) mprotect(sm, guard, PROT_NONE);
    t->stack_lo = sm ? sm + guard : NULL;
    t->stack_hi = t->stack_lo + stack_size;
    rt64_virt_register(t->stack_lo, stack_size, 0x04, 0);
    pthread_mutex_lock(&g_lock); t->tid = g_next_tid; g_next_tid += 4; pthread_mutex_unlock(&g_lock);
    uint8_t *teb = t->teb;
    *(uint64_t *)(teb + 0x00) = ~0ull;                              /* ExceptionList (unused on x64) */
    *(uint64_t *)(teb + TEB_STACK_BASE) = (uint64_t)(uintptr_t)t->stack_hi;
    *(uint64_t *)(teb + TEB_STACK_LIMIT) = (uint64_t)(uintptr_t)t->stack_lo;
    *(uint64_t *)(teb + TEB_SELF) = (uint64_t)(uintptr_t)teb;
    *(uint64_t *)(teb + TEB_CLIENT_PID) = PID;
    *(uint64_t *)(teb + TEB_CLIENT_TID) = t->tid;
    *(uint64_t *)(teb + TEB_PEB) = (uint64_t)(uintptr_t)rt64_peb;
    /* the exe's static TLS: ThreadLocalStoragePointer[tls_index] = this thread's copy of the template */
    if (rt64_image.tls_index_va) {
        size_t tmpl = (size_t)(rt64_image.tls_end - rt64_image.tls_start), total = tmpl + rt64_image.tls_zero_fill;
        uint8_t *blk = rt64_heap_alloc(NULL, 8 /* zero */, total + 16);
        memcpy(blk, (void *)(uintptr_t)rt64_image.tls_start, tmpl);
        uint64_t *arr = rt64_heap_alloc(NULL, 8, 64 * 8);
        arr[*(uint32_t *)(uintptr_t)rt64_image.tls_index_va] = (uint64_t)(uintptr_t)blk;
        *(uint64_t *)(teb + TEB_TLS_POINTER) = (uint64_t)(uintptr_t)arr;
        t->tls_block = blk;
    }
    *(uint64_t *)(teb + TEB_TLS_EXPANSION) = (uint64_t)(uintptr_t)rt64_heap_alloc(NULL, 8, (TLS_MAX - TLS_MIN) * 8);
    *(uint64_t *)(teb + TEB_FLS_DATA) = (uint64_t)(uintptr_t)rt64_heap_alloc(NULL, 8, FLS_MAX * 8);
    CPU *c = &t->cpu;
    c->gs_base = (uint64_t)(uintptr_t)teb;
    c->mxcsr = 0x1F80;
    c->r[4] = ((uint64_t)(uintptr_t)t->stack_hi - 0x100) & ~15ull;
    c->thread = t;
    t_cur = t;
    return t;
}
void rt64_thread_detach(RtThread *t) {
    if (!t) return;
    /* FLS callbacks for this thread's values (kernel32 threads module: call on thread exit) */
    uint64_t *fls = (uint64_t *)(uintptr_t)*(uint64_t *)(t->teb + TEB_FLS_DATA);
    for (int i = 0; i < FLS_MAX; i++)
        if (g_fls_used[i] && g_fls_cb[i] && fls && fls[i]) { uint64_t a = fls[i]; fls[i] = 0; rt64_call_guest(g_fls_cb[i], 1, &a); }
    if (t_cur == t) t_cur = NULL;
    /* the TEB and stack are kept: other threads may still hold pointers into them briefly */
}

/* Host -> guest call. The guest state at the time of the call (we may be inside
 * a shim called from guest code) is saved and restored, so callbacks nest. */
uint64_t rt64_call_guest(uint64_t va, int nargs, const uint64_t *args) {
    RtThread *t = t_cur;
    if (!t) { t = rt64_thread_attach(0); }
    CPU *c = &t->cpu;
    CPU saved = *c;
    uint64_t sp = (c->r[4] - 0x80) & ~15ull;                        /* below anything the caller may still use */
    int extra = nargs > 4 ? nargs - 4 : 0;
    sp -= (uint64_t)((0x20 + 8 * extra + 15) & ~15);
    for (int i = 0; i < extra; i++) M64(sp + 0x20 + 8 * i) = args[4 + i];
    sp -= 8; M64(sp) = 0x00000000DEADC0DEull;                         /* return address: lifted `ret` returns in C, never jumps there */
    c->r[4] = sp;
    static const int REG[4] = { 1, 2, 8, 9 };                      /* rcx rdx r8 r9 */
    for (int i = 0; i < 4; i++) c->r[REG[i]] = i < nargs ? args[i] : 0;
    rt_call(c, va);
    uint64_t r = c->r[0];
    Xmm x0 = c->xmm[0];
    *c = saved;
    c->xmm[0] = x0;                                                 /* float result, if any */
    return r;
}

/* ---------------------------------------------------------------- shims */
/* Last error: the kernel32 module's per-thread slot when it is linked (every K32_ERR goes there),
 * otherwise the TEB. Either way TEB+0x68 is kept equal, for code that reads it directly. */
DWORD *k32_last_error_slot(void) __attribute__((weak));
static DWORD k_GetLastError(void) {
    RtThread *t = t_cur;
    DWORD e = k32_last_error_slot ? *k32_last_error_slot() : (t ? *(uint32_t *)(t->teb + TEB_LAST_ERROR) : 0);
    if (t) *(uint32_t *)(t->teb + TEB_LAST_ERROR) = e;
    return e;
}
static void k_SetLastError(DWORD e) {
    w64_set_last_error(e);
    RtThread *t = t_cur; if (t) *(uint32_t *)(t->teb + TEB_LAST_ERROR) = e;
}
static DWORD k_GetCurrentThreadId(void) { return t_cur ? t_cur->tid : 0; }
static DWORD k_GetCurrentProcessId(void) { return PID; }
static HANDLE k_GetCurrentThread(void) { return (HANDLE)(intptr_t)-2; }
static HANDLE k_GetCurrentProcess(void) { return (HANDLE)(intptr_t)-1; }
static void k_GetCurrentThreadStackLimits(uint64_t *lo, uint64_t *hi) {
    RtThread *t = t_cur; if (!t) return;
    *lo = (uint64_t)(uintptr_t)t->stack_lo; *hi = (uint64_t)(uintptr_t)t->stack_hi;
}
static BOOL k_SetThreadStackGuarantee(DWORD *sz) { if (sz) *sz = 0; return TRUE; }

#define TLS_OUT_OF_INDEXES 0xFFFFFFFFu
static uint64_t *tls_slot(uint32_t i) {
    RtThread *t = t_cur; if (!t) t = rt64_thread_attach(0);
    if (i < TLS_MIN) return (uint64_t *)(t->teb + TEB_TLS_SLOTS) + i;
    return (uint64_t *)(uintptr_t)*(uint64_t *)(t->teb + TEB_TLS_EXPANSION) + (i - TLS_MIN);
}
static DWORD k_TlsAlloc(void) {
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < TLS_MAX; i++) if (!g_tls_used[i]) { g_tls_used[i] = 1; pthread_mutex_unlock(&g_lock); return (DWORD)i; }
    pthread_mutex_unlock(&g_lock);
    return TLS_OUT_OF_INDEXES;
}
static BOOL k_TlsFree(DWORD i) { if (i >= TLS_MAX) return FALSE; g_tls_used[i] = 0; return TRUE; }
static uint64_t k_TlsGetValue(DWORD i) {
    if (i >= TLS_MAX) { w64_set_last_error(87); return 0; }
    w64_set_last_error(0);                                          /* TlsGetValue clears the last error on success */
    return *tls_slot(i);
}
static BOOL k_TlsSetValue(DWORD i, uint64_t v) { if (i >= TLS_MAX) return FALSE; *tls_slot(i) = v; return TRUE; }

static uint64_t *fls_arr(void) { RtThread *t = t_cur; if (!t) t = rt64_thread_attach(0); return (uint64_t *)(uintptr_t)*(uint64_t *)(t->teb + TEB_FLS_DATA); }
static DWORD k_FlsAlloc(uint64_t cb) {
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < FLS_MAX; i++) if (!g_fls_used[i]) { g_fls_used[i] = 1; g_fls_cb[i] = cb; pthread_mutex_unlock(&g_lock); return (DWORD)i; }
    pthread_mutex_unlock(&g_lock);
    return TLS_OUT_OF_INDEXES;
}
static BOOL k_FlsFree(DWORD i) { if (i >= FLS_MAX) return FALSE; g_fls_used[i] = 0; g_fls_cb[i] = 0; return TRUE; }
static uint64_t k_FlsGetValue(DWORD i) { return i < FLS_MAX ? fls_arr()[i] : 0; }
static BOOL k_FlsSetValue(DWORD i, uint64_t v) { if (i >= FLS_MAX) return FALSE; fls_arr()[i] = v; return TRUE; }

/* The game's call stack, from a scan of the guest stack for return addresses into the image
 * (an address whose preceding bytes are a call). Logged when the game quits with an error, so the
 * log shows which code decided to quit. */
void rt64_log_guest_stack(const char *why) {
    RtThread *t = rt64_thread_current();
    if (!t) return;
    uint64_t sp = t->cpu.r[4], hi = (uint64_t)(uintptr_t)t->stack_hi, lo = rt64_image.base + 0x1000,
             end = rt64_image.base + rt64_image.size;      /* text_rva is the last executable section, not .text */
    char b[1024]; size_t k = 0; int n = 0;
    for (uint64_t p = sp & ~7ull; p + 8 <= hi && n < 24; p += 8) {
        uint64_t v = *(uint64_t *)(uintptr_t)p;
        if (v < lo + 6 || v >= end || !rt64_in_image(v)) continue;
        const uint8_t *c = (const uint8_t *)(uintptr_t)v;
        if (c[-5] != 0xE8 && !(c[-6] == 0xFF && c[-5] == 0x15) && !(c[-2] == 0xFF && (c[-1] & 0xF8) == 0xD0)
            && !(c[-3] == 0xFF && (c[-2] & 0x38) == 0x10)) continue;      /* not after a call */
        k += (size_t)snprintf(b + k, sizeof b - k, " %llx", (unsigned long long)v); n++;
        if (k > sizeof b - 24) break;
    }
    rt64_log("%s: guest call stack (return addresses, innermost first):%s", why, n ? b : " (none found)");
}
/* 0.1.117: the same scan for the crash handler: plain write() only (no locks, no stdio) */
void rt64_crash_guest_stack(int fd) {
    RtThread *t = rt64_thread_current();
    if (!t || fd < 0) return;
    uint64_t sp = t->cpu.r[4], hi = (uint64_t)(uintptr_t)t->stack_hi, lo = rt64_image.base + 0x1000,
             end = rt64_image.base + rt64_image.size;
    char b[40 * 19 + 128]; size_t k = 0; int n = 0;
    static const char H[] = "0123456789abcdef";
    const char *h0 = "[rt64] CRASH: guest call stack (return addresses, innermost first):";
    while (*h0) b[k++] = *h0++;
    if (sp < (uint64_t)(uintptr_t)t->stack_lo || sp >= hi) sp = (uint64_t)(uintptr_t)t->stack_lo;
    for (uint64_t p = sp & ~7ull; p + 8 <= hi && n < 40; p += 8) {
        uint64_t v = *(uint64_t *)(uintptr_t)p;
        if (v < lo + 6 || v >= end || !rt64_in_image(v)) continue;
        const uint8_t *c = (const uint8_t *)(uintptr_t)v;
        if (c[-5] != 0xE8 && !(c[-6] == 0xFF && c[-5] == 0x15) && !(c[-2] == 0xFF && (c[-1] & 0xF8) == 0xD0)
            && !(c[-3] == 0xFF && (c[-2] & 0x38) == 0x10)) continue;
        b[k++] = ' ';
        int st = 0; for (int i = 15; i >= 0; i--) { int d = (int)((v >> (4 * i)) & 15); if (d || st || !i) { b[k++] = H[d]; st = 1; } }
        n++;
    }
    if (!n) { const char *z = " (none found)"; while (*z) b[k++] = *z++; }
    b[k++] = '\n';
    for (size_t o = 0; o < k; ) { ssize_t w = write(fd, b + o, k - o); if (w <= 0) break; o += (size_t)w; }
}
static void k_ExitProcess(DWORD code) {
    rt64_log("ExitProcess(%u)", code);
    if (code) rt64_log_guest_stack("ExitProcess");
    fflush(NULL);
    _exit((int)code & 0xFF ? (int)(code & 0xFF) : 0);
}
static BOOL k_TerminateProcess(HANDLE h, DWORD code) {
    if (h == (HANDLE)(intptr_t)-1) { rt64_log("TerminateProcess(self, %u)", code); fflush(NULL); _exit((int)(code & 0xFF)); }
    return FALSE;
}

const W64Shim rt64_thread_shims[] = {
#define S(n) { "KERNEL32.dll", #n, (W64Fn)k_##n }
    S(GetLastError), S(SetLastError), S(GetCurrentThreadId), S(GetCurrentProcessId), S(GetCurrentThread),
    S(GetCurrentProcess), S(GetCurrentThreadStackLimits), S(SetThreadStackGuarantee),
    S(TlsAlloc), S(TlsFree), S(TlsGetValue), S(TlsSetValue), S(FlsAlloc), S(FlsFree), S(FlsGetValue), S(FlsSetValue),
    S(ExitProcess), S(TerminateProcess),
    { "ntdll.dll", "RtlExitUserProcess", (W64Fn)k_ExitProcess },
    { "ntdll.dll", "RtlGetLastWin32Error", (W64Fn)k_GetLastError },
#undef S
    { NULL, NULL, NULL }
};

/* For stub files: run a guest function with rcx = arg (stub_steam.c). */
void w64_call_guest1(void *fn, void *arg) {
    uint64_t a = (uint64_t)(uintptr_t)arg;
    rt64_call_guest((uint64_t)(uintptr_t)fn, 1, &a);
}

/* ------------------------------------------------ main-thread waits (0.1.62)
 * Log 5d880ac7: in the world the game fell to 0.13 fps with the CPU ~80% idle, the GPU idle
 * (vkd3d queue trace: 2.6 s of GPU work in 140 s) and no paging. The main game thread is blocked
 * on something. Every wait it makes (kernel objects, futex locks, condition variables, Sleep) is
 * timed here and charged to the two innermost guest return addresses; one line every 20 s
 * lists where its time went, and any single wait of 2 s or more logs its whole guest stack
 * (at most 10 times). Other threads cost one compare per wait. */
#include <time.h>
int rt64_main_tid;
static _Thread_local int t_main = -1;
static _Thread_local int t_render;            /* 0.1.79: set by rt64_rstate on the game's render thread */
int rt64_is_render(void) { return t_render; }
static int wl_is_main(void) { if (t_main < 0) t_main = rt64_main_tid && (int)gettid() == rt64_main_tid; return t_main; }
static uint64_t wl_now(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec; }
uint64_t rt64_wait_t0(void) { return wl_is_main() || t_render ? wl_now() : 0; }

#define WL_N 64
typedef struct { uint64_t a, b, ns; unsigned n; uint8_t kind; } Wl;
static Wl g_wl[WL_N]; static int g_nwl; static uint64_t g_wl_total, g_wl_other; static int g_wl_big;
static pthread_mutex_t g_wl_mu = PTHREAD_MUTEX_INITIALIZER;
static const char *const wl_kind[] = { "object", "lock", "sleep" };
/* ---- render thread (0.1.79): phase times and its own waits ---- */
static int g_rt_tid; static uint64_t g_rs_ns[6], g_rs_last; static int g_rs_cur; static unsigned g_rs_frames;
static Wl g_rwl[16]; static int g_nrwl; static uint64_t g_rwl_total;
void rt64_rstate(int s) {
    uint64_t now = wl_now();
    if (!t_render) {
        t_render = 1; g_rt_tid = (int)gettid(); g_rs_last = now; g_rs_cur = s;
        { void rt64_pin_fast(const char *); rt64_pin_fast("render"); }   /* no-op if it already submits GPU work */
        return;
    }
    pthread_mutex_lock(&g_wl_mu);
    if (g_rs_cur >= 0 && g_rs_cur < 6) g_rs_ns[g_rs_cur] += now - g_rs_last;
    if (s == 1) g_rs_frames++;
    g_rs_last = now; g_rs_cur = s;
    pthread_mutex_unlock(&g_wl_mu);
}
static long rt_cpu_ticks(int tid) {
    char p[64], b[512]; snprintf(p, sizeof p, "/proc/self/task/%d/stat", tid);
    FILE *f = fopen(p, "r"); if (!f) return -1;
    size_t n = fread(b, 1, sizeof b - 1, f); fclose(f); b[n] = 0;
    char *q = strrchr(b, ')'); if (!q) return -1;
    unsigned long ut = 0, st = 0;
    if (sscanf(q + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %lu %lu", &ut, &st) != 2) return -1;
    return (long)(ut + st);
}
static long rt_majflt(int tid) {
    char p[64], b[512]; snprintf(p, sizeof p, "/proc/self/task/%d/stat", tid);
    FILE *f = fopen(p, "r"); if (!f) return -1;
    size_t n = fread(b, 1, sizeof b - 1, f); fclose(f); b[n] = 0;
    char *q = strrchr(b, ')'); if (!q) return -1;
    unsigned long mj = 0;
    if (sscanf(q + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %lu", &mj) != 1) return -1;
    return (long)mj;
}
static void wl_callers(uint64_t *a, uint64_t *b) {
    RtThread *t = rt64_thread_current(); *a = *b = 0;
    if (!t) return;
    uint64_t sp = t->cpu.r[4], hi = (uint64_t)(uintptr_t)t->stack_hi, lo = rt64_image.base + 0x1000, end = rt64_image.base + rt64_image.size;
    int n = 0;
    for (uint64_t p = sp & ~7ull; p + 8 <= hi && n < 2 && p < sp + 65536; p += 8) {
        uint64_t v = *(uint64_t *)(uintptr_t)p;
        if (v < lo + 6 || v >= end || !rt64_in_image(v)) continue;
        const uint8_t *c = (const uint8_t *)(uintptr_t)v;
        if (c[-5] != 0xE8 && !(c[-6] == 0xFF && c[-5] == 0x15) && !(c[-2] == 0xFF && (c[-1] & 0xF8) == 0xD0)
            && !(c[-3] == 0xFF && (c[-2] & 0x38) == 0x10)) continue;
        if (n++ == 0) *a = v; else *b = v;
    }
}
void rt64_wait_done(uint64_t t0, int kind) {
    if (!t0) return;
    uint64_t dt = wl_now() - t0;
    if (t_render && !wl_is_main()) {
        uint64_t a = 0, b2 = 0; if (dt >= 1000000ull) wl_callers(&a, &b2);
        pthread_mutex_lock(&g_wl_mu);
        g_rwl_total += dt;
        int k = 0; while (k < g_nrwl && !(g_rwl[k].a == a && g_rwl[k].b == b2 && g_rwl[k].kind == kind)) k++;
        if (k == g_nrwl && g_nrwl < 16) { g_rwl[k].a = a; g_rwl[k].b = b2; g_rwl[k].kind = (uint8_t)kind; g_rwl[k].ns = 0; g_rwl[k].n = 0; g_nrwl++; }
        if (k < g_nrwl) { g_rwl[k].ns += dt; g_rwl[k].n++; }
        pthread_mutex_unlock(&g_wl_mu);
        return;
    }
    if (dt < 1000000ull) { pthread_mutex_lock(&g_wl_mu); g_wl_total += dt; g_wl_other += dt; pthread_mutex_unlock(&g_wl_mu); return; }
    uint64_t a, b; wl_callers(&a, &b);
    pthread_mutex_lock(&g_wl_mu);
    g_wl_total += dt;
    int k = 0; while (k < g_nwl && !(g_wl[k].a == a && g_wl[k].b == b && g_wl[k].kind == kind)) k++;
    if (k == g_nwl) { if (g_nwl < WL_N) { g_wl[k].a = a; g_wl[k].b = b; g_wl[k].kind = (uint8_t)kind; g_wl[k].ns = 0; g_wl[k].n = 0; g_nwl++; } else k = -1; }
    if (k >= 0) { g_wl[k].ns += dt; g_wl[k].n++; } else g_wl_other += dt;
    int big = dt >= 2000000000ull && g_wl_big < 10 ? ++g_wl_big : 0;
    pthread_mutex_unlock(&g_wl_mu);
    if (big) { char w[96]; snprintf(w, sizeof w, "main thread waited %.1f s (%s)", dt / 1e9, wl_kind[kind % 3]); rt64_log_guest_stack(w); }
}
void rt64_wait_report(double secs) {
    Wl c[WL_N]; int n; uint64_t total, other;
    pthread_mutex_lock(&g_wl_mu);
    n = g_nwl; memcpy(c, g_wl, sizeof c); total = g_wl_total; other = g_wl_other;
    g_nwl = 0; g_wl_total = g_wl_other = 0;
    pthread_mutex_unlock(&g_wl_mu);
    if (!total) return;
    for (int i = 0; i < n; i++) for (int j = i + 1; j < n; j++) if (c[j].ns > c[i].ns) { Wl t = c[i]; c[i] = c[j]; c[j] = t; }
    char line[900]; int o = snprintf(line, sizeof line, "main thread waits: %.1f s of %.0f s;", total / 1e9, secs);
    for (int i = 0; i < n && i < 6 && o < (int)sizeof line - 80; i++)
        o += snprintf(line + o, sizeof line - o, " %llx<-%llx %s %.2f s x%u;", (unsigned long long)c[i].a, (unsigned long long)c[i].b,
                      wl_kind[c[i].kind % 3], c[i].ns / 1e9, c[i].n);
    if (other) snprintf(line + o, sizeof line - o, " short waits %.2f s", other / 1e9);
    rt64_log("%s", line);
    /* render thread: where its 20 s went */
    Wl rc[16]; int rn; uint64_t rtot, ph[6]; unsigned fr; int tid;
    pthread_mutex_lock(&g_wl_mu);
    rn = g_nrwl; memcpy(rc, g_rwl, sizeof rc); rtot = g_rwl_total; memcpy(ph, g_rs_ns, sizeof ph); fr = g_rs_frames; tid = g_rt_tid;
    g_nrwl = 0; g_rwl_total = 0; memset(g_rs_ns, 0, sizeof g_rs_ns); g_rs_frames = 0;
    pthread_mutex_unlock(&g_wl_mu);
    if (!tid) return;
    static long last_ticks = -1; long ticks = rt_cpu_ticks(tid); double cpu = last_ticks >= 0 && ticks >= 0 ? (ticks - last_ticks) / 100.0 : -1; last_ticks = ticks;
    for (int i = 0; i < rn; i++) for (int j = i + 1; j < rn; j++) if (rc[j].ns > rc[i].ns) { Wl t = rc[i]; rc[i] = rc[j]; rc[j] = t; }
    o = snprintf(line, sizeof line, "render thread: %u frames; waiting for work %.1f s, phase 3 %.1f s, phase 4 %.1f s, phase 5 %.1f s; CPU %.1f s; waits %.1f s:",
                 fr, ph[1] / 1e9, ph[3] / 1e9, ph[4] / 1e9, ph[5] / 1e9, cpu, rtot / 1e9);
    for (int i = 0; i < rn && i < 6 && o < (int)sizeof line - 80; i++)
        o += snprintf(line + o, sizeof line - o, " %llx<-%llx %s %.2f s x%u;", (unsigned long long)rc[i].a, (unsigned long long)rc[i].b,
                      wl_kind[rc[i].kind % 3], rc[i].ns / 1e9, rc[i].n);
    rt64_log("%s", line);
    static long last_mj = -1; long mj = rt_majflt(tid);
    if (last_mj >= 0 && mj >= 0) rt64_log("render thread: %ld page faults that read from storage in %.0f s", mj - last_mj, secs);
    last_mj = mj;
    void br12_render_calls_report(void) __attribute__((weak));
    if (br12_render_calls_report) br12_render_calls_report();
}

/* ------------------------------------------------ freeze detector (0.1.63)
 * Log 0bcc50d5: in the 0.13 fps stretch the main game thread was neither running (~0.04 cores)
 * nor in any wait the wait log tracks (0.1-0.6 s of 20 s), and the GPU was idle. Always on, no
 * profiler needed: a watchdog thread checks the present counter every 250 ms; when no frame has
 * been presented for 3 s (and again at 10 s of the same freeze) it records, for the main thread:
 * its kernel state, wait channel and current system call (/proc/self/task/<tid>/stat, wchan,
 * syscall), its native call stack (frame-pointer walk from a signal, inside its own stack bounds,
 * resolved with dladdr to library+offset) and its guest call stack. At most 8 records a session. */
#include <signal.h>
#include <ucontext.h>
#include <dlfcn.h>
#include <sys/syscall.h>
#include <stdatomic.h>
extern _Atomic unsigned br12_presents __attribute__((weak));
static RtThread *g_main_rt;
static uintptr_t g_fz_lo, g_fz_hi;
static uintptr_t g_fz_pc[32]; static volatile int g_fz_n; static _Atomic int g_fz_done;
static void fz_handler(int sig, siginfo_t *si, void *uc_) {
    (void)sig; (void)si;
    int n = 0;
#if defined(__aarch64__)
    ucontext_t *uc = uc_;
    uintptr_t pc = uc->uc_mcontext.pc, lr = uc->uc_mcontext.regs[30], fp = uc->uc_mcontext.regs[29];
    g_fz_pc[n++] = pc; g_fz_pc[n++] = lr;
    while (n < 32 && fp >= g_fz_lo && fp + 16 <= g_fz_hi && !(fp & 15)) {
        uintptr_t nfp = ((uintptr_t *)fp)[0], ret = ((uintptr_t *)fp)[1];
        if (!ret) break;
        g_fz_pc[n++] = ret;
        if (nfp <= fp) break;
        fp = nfp;
    }
#else
    (void)uc_;
#endif
    g_fz_n = n;
    atomic_store(&g_fz_done, 1);
}
static void fz_guest_stack(char *b, size_t cap) {
    RtThread *t = g_main_rt; size_t k = 0; int n = 0; b[0] = 0;
    if (!t) return;
    uint64_t sp = t->cpu.r[4], hi = (uint64_t)(uintptr_t)t->stack_hi, lo = rt64_image.base + 0x1000, end = rt64_image.base + rt64_image.size;
    for (uint64_t p = sp & ~7ull; p + 8 <= hi && n < 20 && p < sp + (1u << 20); p += 8) {
        uint64_t v = *(uint64_t *)(uintptr_t)p;
        if (v < lo + 6 || v >= end || !rt64_in_image(v)) continue;
        const uint8_t *c = (const uint8_t *)(uintptr_t)v;
        if (c[-5] != 0xE8 && !(c[-6] == 0xFF && c[-5] == 0x15) && !(c[-2] == 0xFF && (c[-1] & 0xF8) == 0xD0)
            && !(c[-3] == 0xFF && (c[-2] & 0x38) == 0x10)) continue;
        k += (size_t)snprintf(b + k, cap - k, " %llx", (unsigned long long)v); n++;
        if (k > cap - 24) break;
    }
}
static void fz_read(const char *path, char *out, size_t cap) {
    out[0] = 0; FILE *f = fopen(path, "r"); if (!f) { snprintf(out, cap, "?"); return; }
    size_t n = fread(out, 1, cap - 1, f); fclose(f); out[n] = 0;
    for (size_t i = 0; i < n; i++) if (out[i] == '\n') out[i] = ' ';
    while (n && out[n - 1] == ' ') out[--n] = 0;
}
static void fz_record(double secs) {
    int tid = rt64_main_tid;
    char p[96], st[512], wchan[96], sc[160], state = '?';
    snprintf(p, sizeof p, "/proc/self/task/%d/stat", tid); fz_read(p, st, sizeof st);
    { char *q = strrchr(st, ')'); if (q && q[1] == ' ') state = q[2]; }
    snprintf(p, sizeof p, "/proc/self/task/%d/wchan", tid); fz_read(p, wchan, sizeof wchan);
    snprintf(p, sizeof p, "/proc/self/task/%d/syscall", tid); fz_read(p, sc, sizeof sc);
    atomic_store(&g_fz_done, 0); g_fz_n = 0;
    syscall(SYS_tgkill, getpid(), tid, SIGRTMIN + 4);
    for (int i = 0; i < 40 && !atomic_load(&g_fz_done); i++) usleep(5000);
    char nat[900]; size_t k = 0; nat[0] = 0;
    for (int i = 0; i < g_fz_n && k < sizeof nat - 80; i++) {
        Dl_info di; const char *lib = "?"; uintptr_t off = g_fz_pc[i];
        if (dladdr((void *)g_fz_pc[i], &di) && di.dli_fname) {
            lib = strrchr(di.dli_fname, '/') ? strrchr(di.dli_fname, '/') + 1 : di.dli_fname;
            off = g_fz_pc[i] - (uintptr_t)di.dli_fbase;
            if (di.dli_sname && strcmp(lib, "libmain.so")) { k += (size_t)snprintf(nat + k, sizeof nat - k, " %s:%s", lib, di.dli_sname); continue; }
        }
        k += (size_t)snprintf(nat + k, sizeof nat - k, " %s+%#lx", lib, (unsigned long)off);
    }
    char gs[600]; fz_guest_stack(gs, sizeof gs);
    rt64_log("freeze: no frame for %.0f s; main thread state %c, wchan %s, syscall %s", secs, state, wchan[0] ? wchan : "-", sc[0] ? sc : "-");
    rt64_log("freeze: main thread native stack:%s", g_fz_n ? nat : " (no answer)");
    rt64_log("freeze: main thread guest stack:%s", gs[0] ? gs : " (none found)");
}
static void *fz_watch(void *arg) {
    (void)arg;
    if (!&br12_presents) return NULL;
    unsigned last = atomic_load(&br12_presents); uint64_t t_last = wl_now(); int stage = 0, records = 0;
    for (;;) {
        usleep(250000);
        unsigned pnow = atomic_load(&br12_presents); uint64_t now = wl_now();
        if (pnow != last) { last = pnow; t_last = now; stage = 0; continue; }
        if (!pnow || records >= 8) continue;                     /* before the first frame: start-up, not a freeze */
        double s = (now - t_last) / 1e9;
        if ((stage == 0 && s >= 3.0) || (stage == 1 && s >= 10.0)) { fz_record(s); stage++; records++; }
    }
    return NULL;
}
/* called on the main game thread before the entry point */
void rt64_mark_main(void) {
    rt64_main_tid = (int)gettid();
    g_main_rt = rt64_thread_current();
    pthread_attr_t a; void *base = NULL; size_t size = 0;
    if (!pthread_getattr_np(pthread_self(), &a)) { pthread_attr_getstack(&a, &base, &size); pthread_attr_destroy(&a); }
    g_fz_lo = (uintptr_t)base; g_fz_hi = (uintptr_t)base + size;
    struct sigaction sa; memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = fz_handler; sa.sa_flags = SA_SIGINFO | SA_RESTART; sigemptyset(&sa.sa_mask);
    sigaction(SIGRTMIN + 4, &sa, NULL);
    pthread_t th; if (!pthread_create(&th, NULL, fz_watch, NULL)) pthread_detach(th);
}
