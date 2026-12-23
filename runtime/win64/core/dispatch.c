/* Shim registry, import thunks and the entry points lifted code calls
 * (rt_call, rt_trap, rt_cpuid, rt_rdtsc). See rt64.h for the calling contract. */
#include "core_int.h"
#include <stdarg.h>
#include <stdatomic.h>
#include <time.h>
#include <ctype.h>
#include <unistd.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/prctl.h>
#include <sys/resource.h>

/* ------------------------------------------------------------- registry */
typedef struct { const W64Shim *t; int prio; unsigned flags; } Table;
static Table g_tables[64]; static int g_ntables;
static pthread_mutex_t g_reg_lock = PTHREAD_MUTEX_INITIALIZER;

void rt64_register_shims_ex(const W64Shim *t, int prio, unsigned flags) {
    if (!t) return;
    pthread_mutex_lock(&g_reg_lock);
    if (g_ntables < 64) g_tables[g_ntables++] = (Table){ t, prio, flags };
    pthread_mutex_unlock(&g_reg_lock);
}
void rt64_register_shims(const W64Shim *t, int prio) { rt64_register_shims_ex(t, prio, 0); }

/* "KERNEL32.dll", "kernel32", "C:\\x\\Kernel32.DLL" -> "kernel32" */
static void base_dll(const char *dll, char *out, size_t n) {
    const char *s = dll ? dll : "";
    const char *p = strrchr(s, '\\'); if (p) s = p + 1;
    p = strrchr(s, '/'); if (p) s = p + 1;
    size_t k = 0;
    for (; *s && k + 1 < n; s++) out[k++] = (char)tolower((unsigned char)*s);
    out[k] = 0;
    if (k > 4 && !strcmp(out + k - 4, ".dll")) out[k - 4] = 0;
}
/* api-ms-win-* and kernelbase forward to kernel32/ntdll names */
static int forwards_to_kernel(const char *b) {
    return !strncmp(b, "api-ms-win-", 11) || !strncmp(b, "ext-ms-win-", 11) || !strcmp(b, "kernelbase");
}
typedef struct { W64Fn fn; unsigned flags; int prio; } Found;
static Found find(const char *dll, const char *name) {
    char want[128], have[128];
    base_dll(dll, want, sizeof want);
    int fwd = forwards_to_kernel(want);
    Found best = { NULL, 0, -1 };
    pthread_mutex_lock(&g_reg_lock);
    for (int i = 0; i < g_ntables; i++)
        for (const W64Shim *e = g_tables[i].t; e->name; e++) {
            if (strcmp(e->name, name)) continue;
            base_dll(e->dll, have, sizeof have);
            int ok = !strcmp(have, want) || (fwd && (!strcmp(have, "kernel32") || !strcmp(have, "ntdll")));
            if (ok && g_tables[i].prio > best.prio) best = (Found){ e->fn, g_tables[i].flags, g_tables[i].prio };
        }
    pthread_mutex_unlock(&g_reg_lock);
    return best;
}

/* -------------------------------------------------------------- thunks
 * A thunk is an address in a runtime-owned block; the block is never executed,
 * the address only identifies the import when lifted code calls it. */
#define MAX_THUNKS 8192
typedef struct { W64Fn fn; unsigned flags; char name[96]; } Thunk;
static Thunk *g_thunks; static int g_nthunks;
static uint8_t *g_thunk_base;
static pthread_mutex_t g_thunk_lock = PTHREAD_MUTEX_INITIALIZER;

static void thunks_init(void) {
    if (g_thunk_base) return;
    g_thunk_base = rt64_mmap(MAX_THUNKS * 16);
    g_thunks = rt64_mmap(MAX_THUNKS * sizeof(Thunk));
    memset(g_thunk_base, 0xCC, MAX_THUNKS * 16);      /* int3, if anything ever looks */
}
int rt64_is_thunk(uint64_t va) {
    return g_thunk_base && va >= (uint64_t)g_thunk_base && va < (uint64_t)g_thunk_base + (uint64_t)g_nthunks * 16;
}
static uint64_t make_thunk(const char *dll, const char *name, Found f) {
    thunks_init();
    char key[96]; snprintf(key, sizeof key, "%s!%s", dll, name);
    pthread_mutex_lock(&g_thunk_lock);
    for (int i = 0; i < g_nthunks; i++)
        if (!strcasecmp(g_thunks[i].name, key)) { pthread_mutex_unlock(&g_thunk_lock); return (uint64_t)g_thunk_base + i * 16; }
    if (g_nthunks >= MAX_THUNKS) { pthread_mutex_unlock(&g_thunk_lock); rt64_log("thunk table full"); exit(RT64_EXIT_TRAP); }
    int i = g_nthunks++;
    g_thunks[i].fn = f.fn; g_thunks[i].flags = f.flags;
    snprintf(g_thunks[i].name, sizeof g_thunks[i].name, "%s", key);
    pthread_mutex_unlock(&g_thunk_lock);
    return (uint64_t)g_thunk_base + i * 16;
}
uint64_t rt64_thunk_of(const char *dll, const char *name) {
    Found f = find(dll, name);
    if (!f.fn) rt64_log("import not implemented (traps if called): %s!%s", dll, name);
    return make_thunk(dll, name, f);
}
uint64_t rt64_proc_address(const char *dll, const char *name) {
    Found f = find(dll, name);
    return f.fn ? make_thunk(dll, name, f) : 0;
}
/* name only, any module (GetProcAddress on a module the registry knows under another name) */
uint64_t rt64_proc_address_any(const char *name) {
    pthread_mutex_lock(&g_reg_lock);
    const char *dll = NULL; int prio = -1;
    for (int i = 0; i < g_ntables; i++)
        for (const W64Shim *e = g_tables[i].t; e->name; e++)
            if (!strcmp(e->name, name) && g_tables[i].prio > prio) { dll = e->dll; prio = g_tables[i].prio; }
    pthread_mutex_unlock(&g_reg_lock);
    return dll ? rt64_proc_address(dll, name) : 0;
}

/* ----------------------------------------------------------- calls */
typedef uint64_t (*Fn14)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                         uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
typedef double (*Fn14d)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                        uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
static int g_trace_shims = -1;

static void call_shim(CPU *c, Thunk *t) {
    if (!t->fn) {
        rt64_log("called an import with no implementation: %s (return address %#llx)", t->name,
                 (unsigned long long)M64(c->r[4]));
        rt64_dump_trace();
        const char *nf = getenv("RT64_MISSING_FILE");
        if (nf) { FILE *f = fopen(nf, "a"); if (f) { fprintf(f, "%s\n", t->name); fclose(f); } }
        exit(RT64_EXIT_MISSING);
    }
    if (g_trace_shims < 0) g_trace_shims = getenv("RT64_TRACE_SHIMS") != NULL;
    uint64_t *sp = (uint64_t *)(uintptr_t)c->r[4];   /* [0] return address, [1..4] shadow space, [5..] args 5+ */
    if (g_trace_shims) rt64_log("shim %s(%#llx, %#llx, %#llx, %#llx)", t->name, (unsigned long long)c->r[1],
                                (unsigned long long)c->r[2], (unsigned long long)c->r[8], (unsigned long long)c->r[9]);
    if (t->flags & W64_FLOAT_ARGS) {
        ((void (*)(CPU *))t->fn)(c);
    } else if (t->flags & W64_FLOAT_RET) {
        double d = ((Fn14d)t->fn)(c->r[1], c->r[2], c->r[8], c->r[9], sp[5], sp[6], sp[7], sp[8], sp[9], sp[10],
                                  sp[11], sp[12], sp[13], sp[14]);
        c->xmm[0].d[0] = d; c->xmm[0].d[1] = 0;
    } else {
        c->r[0] = ((Fn14)t->fn)(c->r[1], c->r[2], c->r[8], c->r[9], sp[5], sp[6], sp[7], sp[8], sp[9], sp[10],
                                sp[11], sp[12], sp[13], sp[14]);
    }
    c->r[4] += 8;                                    /* pop the return address (the caller's ret slot) */
}

static void (*find_in(const RtFunc *t, size_t n, uint64_t va))(CPU *) {
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t m = (lo + hi) / 2;
        if (t[m].va == va) return t[m].fn;
        if (t[m].va < va) lo = m + 1; else hi = m;
    }
    return NULL;
}
/* Indirect-call cache. Every vtable / function-pointer call in the lifted game comes here, and the
 * binary search over ~492k functions (7.8 MB table, ~19 dependent cache misses) cost microseconds
 * per call. One 64-bit word per slot, so concurrent threads never see a torn entry:
 * high 32 bits = guest address - 0x140000000, low 32 bits = host function - rt_call (signed). */
#define CC_BITS 16
static _Atomic uint64_t g_cc[1u << CC_BITS];
static inline uint32_t cc_idx(uint64_t off) { return (uint32_t)((off * 0x9E3779B97F4A7C15ull) >> (64 - CC_BITS)); }
static void (*find_uncached(uint64_t va))(CPU *) {
    void (*fn)(CPU *) = find_in(rt64_funcs, rt64_nfuncs, va);
    if (fn) return fn;
    const RtGuestDll *g = rt64_guest_dll_of(va);             /* a recompiled DLL (bink2w64) */
    return g ? find_in(g->funcs, g->nfuncs, va) : NULL;
}
static void (*lookup(uint64_t va))(CPU *) {
    uint64_t off = va - 0x140000000ull;
    if (off >> 32) return find_uncached(va);
    _Atomic uint64_t *slot = &g_cc[cc_idx(off)];
    uint64_t e = atomic_load_explicit(slot, memory_order_relaxed);
    if ((e >> 32) == off && (uint32_t)e)
        return (void (*)(CPU *))((uintptr_t)rt_call + (intptr_t)(int32_t)(uint32_t)e);
    void (*fn)(CPU *) = find_uncached(va);
    if (fn) {
        intptr_t d = (intptr_t)(uintptr_t)fn - (intptr_t)(uintptr_t)rt_call;
        if (d == (int32_t)d && d) atomic_store_explicit(slot, off << 32 | (uint32_t)(int32_t)d, memory_order_relaxed);
    }
    return fn;
}

static void need(CPU *c, uint64_t t) {
    rt64_log("need lifted code for %#llx (return address %#llx)", (unsigned long long)t, (unsigned long long)M64(c->r[4]));
    const char *nf = getenv("RT64_NEED_FILE");
    if (nf) { FILE *f = fopen(nf, "a"); if (f) { fprintf(f, "%llx\n", (unsigned long long)t); fclose(f); } }
    rt64_dump_trace();
    exit(RT64_EXIT_NEED);
}

int br12_try_call(CPU *c, uint64_t t) __attribute__((weak));
void rt_call(CPU *c, uint64_t t) {
    if (rt64_is_thunk(t)) { call_shim(c, &g_thunks[(t - (uint64_t)g_thunk_base) / 16]); return; }
    /* Only addresses inside the game image or a recompiled DLL can be lifted code. Anything else is
     * a host function the game reached through a COM vtable (vkd3d-proton's D3D12 methods): go
     * straight there instead of first searching ~492k game functions for it, which was 35-40% of
     * the streaming thread's time (log 8283b021). */
    if (rt64_in_image(t) || rt64_guest_dll_of(t)) {
        void (*fn)(CPU *) = lookup(t);
        if (fn) { fn(c); return; }
        need(c, t);
    }
    if (br12_try_call && br12_try_call(c, t)) return;      /* a D3D12 (vkd3d-proton) method */
    rt64_log("call to %#llx: not in the image and not an import", (unsigned long long)t);
    { void rt64_log_guest_stack(const char *why); rt64_log_guest_stack("bad call"); }
    rt_trap(c, t, "bad call target");
}

void rt_trap(CPU *c, uint64_t at, const char *why) {
    rt64_log("TRAP at %#llx: %s", (unsigned long long)at, why);
    static const char *const N[16] = { "rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
                                       "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15" };
    for (int i = 0; i < 16; i += 4)
        rt64_log("  %-3s %016llx  %-3s %016llx  %-3s %016llx  %-3s %016llx", N[i], (unsigned long long)c->r[i],
                 N[i + 1], (unsigned long long)c->r[i + 1], N[i + 2], (unsigned long long)c->r[i + 2], N[i + 3], (unsigned long long)c->r[i + 3]);
    rt64_dump_trace();
    exit(RT64_EXIT_TRAP);
}

/* CPUID: only what the lifter executes. SSE3, SSSE3, SSE4.1, CX16, POPCNT, LZCNT;
 * no SSE4.2, AES, PCLMUL, MOVBE, AVX, FMA or BMI (xgetbv also reports no AVX state). */
void rt_cpuid(CPU *c) {
    uint32_t leaf = (uint32_t)c->r[0], sub = (uint32_t)c->r[1], a = 0, b = 0, cc = 0, d = 0;
    static const char brand[48] = "Spider-Man Recompiled ARM64 CPU                ";
    switch (leaf) {
    case 0: a = 0xB; b = 0x756E6547; d = 0x49656E69; cc = 0x6C65746E; break;   /* "GenuineIntel" */
    case 1:
        a = 0x000906EA;                                   /* family 6 model 0x9E: a plain Skylake-class part */
        b = (rt64_ncpu & 0xFF) << 16 | 8 << 8;            /* logical processors, clflush 64 */
        cc = 1u << 0 | 1u << 9 | 1u << 13 | 1u << 19 | 1u << 23;    /* SSE3 SSSE3 CX16 SSE4.1 POPCNT */
        d = 1u << 0 | 1u << 4 | 1u << 8 | 1u << 15 | 1u << 19 | 1u << 23 | 1u << 24 | 1u << 25 | 1u << 26 | 1u << 28;
        break;                                            /* FPU TSC CX8 CMOV CLFSH MMX FXSR SSE SSE2 HTT */
    case 4:                                               /* cache topology: one core-shared L3 */
        if (sub == 0) { a = 0x121 | ((rt64_ncpu - 1) << 26); b = 0x01C0003F; cc = 0x3F; }
        else if (sub == 1) { a = 0x122 | ((rt64_ncpu - 1) << 26); b = 0x01C0003F; cc = 0x3F; }
        else if (sub == 2) { a = 0x143 | ((rt64_ncpu - 1) << 26); b = 0x03C0003F; cc = 0x3FF; }
        else if (sub == 3) { a = 0x163 | ((rt64_ncpu - 1) << 26) | ((rt64_ncpu - 1) << 14); b = 0x03C0003F; cc = 0x1FFF; }
        break;
    case 7: break;                                        /* no AVX2/BMI/ERMS */
    case 0xB:
        if (sub == 0) { a = 0; b = 1; cc = 0x100; }
        else if (sub == 1) { a = 4; b = rt64_ncpu; cc = 0x201; }
        else { cc = sub; }
        d = 0;
        break;
    case 0x80000000: a = 0x80000004; break;
    case 0x80000001: cc = 1u << 5; d = 1u << 29 | 1u << 11 | 1u << 20; break;   /* LZCNT; LM SYSCALL NX */
    case 0x80000002: case 0x80000003: case 0x80000004:
        memcpy(&a, brand + (leaf - 0x80000002) * 16, 4); memcpy(&b, brand + (leaf - 0x80000002) * 16 + 4, 4);
        memcpy(&cc, brand + (leaf - 0x80000002) * 16 + 8, 4); memcpy(&d, brand + (leaf - 0x80000002) * 16 + 12, 4);
        break;
    }
    c->r[0] = a; c->r[3] = b; c->r[1] = cc; c->r[2] = d;
}

/* Monotonic nanoseconds from the ARM generic timer (CNTVCT_EL0), read directly: a register read
   instead of a clock_gettime call. The game executes rdtsc at 1,315 places and asks for
   QueryPerformanceCounter all the time; through the vDSO that was 10-16% of all CPU time in the
   0.1.47-0.1.51 profiles. Anchored to CLOCK_MONOTONIC at start-up, so both clocks agree; falls back to
   clock_gettime if the counter looks wrong. */
static uint64_t g_cnt_mult; static int64_t g_cnt_off; static int g_cnt_ok = -1;
static uint64_t mono_slow(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec; }
#if defined(__aarch64__)
static inline uint64_t cntvct(void) { uint64_t v; __asm__ volatile("mrs %0, cntvct_el0" : "=r"(v)); return v; }
static inline uint64_t cnt_ns(uint64_t v) { return (uint64_t)(((unsigned __int128)v * g_cnt_mult) >> 32); }
#endif
__attribute__((constructor)) static void cnt_init(void) {
#if defined(__aarch64__)
    uint64_t f; __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
    if (f < 1000000 || f > 1000000000) { g_cnt_ok = 0; return; }
    g_cnt_mult = (uint64_t)(((unsigned __int128)1000000000ull << 32) / f);
    uint64_t a = cntvct(), m0 = mono_slow(), b = cntvct();
    if (b < a) { g_cnt_ok = 0; return; }
    struct timespec w = { 0, 2000000 }; nanosleep(&w, NULL);      /* the counter must track real time */
    uint64_t c = cntvct(), m1 = mono_slow();
    int64_t dc = (int64_t)(cnt_ns(c) - cnt_ns(a)), dm = (int64_t)(m1 - m0);
    if (dm <= 0 || dc < dm / 2 || dc > dm * 2) { g_cnt_ok = 0; return; }
    g_cnt_off = (int64_t)m0 - (int64_t)cnt_ns(a + (b - a) / 2);
    g_cnt_ok = 1;
#else
    g_cnt_ok = 0;
#endif
}
uint64_t rt64_mono_ns(void) {
#if defined(__aarch64__)
    if (__builtin_expect(g_cnt_ok > 0, 1)) return cnt_ns(cntvct()) + (uint64_t)g_cnt_off;
#endif
    return mono_slow();
}

/* 0.1.140: the game's clock, shared. TJ's 0.1.139 log: on the SM6125 one read of the timer register costs 254 ns
 * (the kernel traps it: the Cortex-A73-based cores' timer erratum also turns off the vDSO, so clock_gettime is a
 * 464 ns system call) and only the coarse clock is cheap (26 ns, but it moves once a kernel tick, 4 ms). The game
 * reads the clock at 1,315 rdtsc sites plus QueryPerformanceCounter all the time (10-16% of all CPU time in the
 * 0.1.47-0.1.51 profiles when it went through the system call). Now one thread on a slow core reads the real clock
 * every ~100 us and publishes it; a game read is one load of that value and a coarse-clock read (~30 ns), the later
 * of the two, so time still moves if that thread is held up. Values only ever go forward, for every thread alike.
 * A read that keeps getting the same value at the same place (a wait loop such as "spin until 2 us have passed")
 * gets the real clock after 16 such reads, and publishes it, so short waits still end on time.
 * RT64_FASTCLOCK=0: every read goes to the timer register as before. */
static _Atomic uint64_t g_fc_now __attribute__((aligned(64)));
static _Atomic int g_fc_used __attribute__((aligned(64)));
static _Atomic int g_fc_on = -1;
static _Atomic unsigned long long g_fc_reads[3], g_fc_exact, g_fc_wakes;
static pthread_once_t g_fc_once = PTHREAD_ONCE_INIT;
static void fc_publish(uint64_t v) {
    uint64_t cur = atomic_load_explicit(&g_fc_now, memory_order_relaxed);
    while (cur < v && !atomic_compare_exchange_weak_explicit(&g_fc_now, &cur, v, memory_order_release, memory_order_relaxed)) {}
}
static uint64_t coarse_ns(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC_COARSE, &ts); return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec; }
static int slow_cores(cpu_set_t *cs) {        /* the cores whose top speed is below the fastest one's */
    unsigned long f[64]; int n = 0; unsigned long top = 0;
    for (int i = 0; i < 64; i++) {
        char p[96]; snprintf(p, sizeof p, "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", i);
        FILE *fp = fopen(p, "r"); if (!fp) { f[i] = 0; if (i >= 8) break; continue; }
        if (fscanf(fp, "%lu", &f[i]) != 1) f[i] = 0;
        fclose(fp); n = i + 1; if (f[i] > top) top = f[i];
    }
    CPU_ZERO(cs); int k = 0;
    for (int i = 0; i < n; i++) if (f[i] && f[i] < top) { CPU_SET(i, cs); k++; }
    return k;
}
static void *fc_thread(void *arg) {
    (void)arg;
    prctl(PR_SET_NAME, "rt64 clock", 0, 0, 0);
    prctl(PR_SET_TIMERSLACK, 1000ul, 0, 0, 0);          /* wake on time (the default slack is 50 us) */
    cpu_set_t cs; if (slow_cores(&cs)) sched_setaffinity(0, sizeof cs, &cs);
    setpriority(PRIO_PROCESS, 0, -10);                  /* ahead of busy threads on those cores (it runs ~5 us at a time) */
    unsigned idle = 0;
    for (unsigned long long n = 1;; n++) {
        fc_publish(rt64_mono_ns());
        atomic_fetch_add_explicit(&g_fc_wakes, 1, memory_order_relaxed);
        if ((n & 1023) == 0) {                          /* ~every 0.1 s: has the game read the clock since? */
            if (atomic_exchange_explicit(&g_fc_used, 0, memory_order_relaxed)) idle = 0; else if (idle < 1000) idle++;
        }
        /* nobody reading for ~1 s (the game paused or in the background): every 4 ms, which the coarse clock covers */
        struct timespec ts = { 0, idle >= 10 ? 4000000 : 100000 };
        nanosleep(&ts, NULL);
        if (idle >= 10 && atomic_load_explicit(&g_fc_used, memory_order_relaxed)) idle = 0;
    }
    return NULL;
}
static void fc_start(void) {
    const char *e = getenv("RT64_FASTCLOCK");
    if ((e && *e == '0') || g_cnt_ok < 0) { atomic_store(&g_fc_on, 0); return; }
    fc_publish(rt64_mono_ns());
    pthread_attr_t a; pthread_attr_init(&a); pthread_attr_setstacksize(&a, 64 << 10); pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    pthread_t t; int ok = pthread_create(&t, &a, fc_thread, NULL) == 0;
    pthread_attr_destroy(&a);
    atomic_store(&g_fc_on, ok);
}
static __thread const void *t_fc_site; static __thread uint64_t t_fc_val; static __thread unsigned t_fc_same, t_fc_n[3];
/* kind 0 rdtsc, 1 QueryPerformanceCounter (and the like), 2 tick counts; site: where the read is made, to see wait loops */
uint64_t rt64_game_ns(int kind, const void *site) {
    if (__builtin_expect(++t_fc_n[kind] >= 4096, 0)) { atomic_fetch_add_explicit(&g_fc_reads[kind], t_fc_n[kind], memory_order_relaxed); t_fc_n[kind] = 0; }
    int on = atomic_load_explicit(&g_fc_on, memory_order_relaxed);
    if (__builtin_expect(on < 0, 0)) { pthread_once(&g_fc_once, fc_start); on = atomic_load(&g_fc_on); }
    if (!on) return rt64_mono_ns();
    if (!atomic_load_explicit(&g_fc_used, memory_order_relaxed)) atomic_store_explicit(&g_fc_used, 1, memory_order_relaxed);
    uint64_t v = atomic_load_explicit(&g_fc_now, memory_order_acquire), c = coarse_ns();
    if (c > v) v = c;
    if (site == t_fc_site && v == t_fc_val) {
        if (++t_fc_same >= 16) {                        /* a wait loop: the real clock, for everyone */
            uint64_t x = rt64_mono_ns();
            if (x > v) { fc_publish(x); v = x; }
            atomic_fetch_add_explicit(&g_fc_exact, 1, memory_order_relaxed);
        }
    } else { t_fc_site = site; t_fc_same = 0; }
    t_fc_val = v;
    return v;
}
/* one line for the 20 s report (main_android.c) */
void rt64_clock_report(double secs) {
    static unsigned long long l[3], le, lw;
    unsigned long long r[3], e = atomic_load(&g_fc_exact), w = atomic_load(&g_fc_wakes);
    for (int i = 0; i < 3; i++) r[i] = atomic_load(&g_fc_reads[i]);
    unsigned long long d[3] = { r[0] - l[0], r[1] - l[1], r[2] - l[2] }, all = d[0] + d[1] + d[2];
    int on = atomic_load(&g_fc_on);
    if (all)
        rt64_log("clock: the game read the clock %llu times in %.0f s (rdtsc %llu, QueryPerformanceCounter %llu, tick counts %llu; counted in steps of 4096 per thread); %s; %llu reads in wait loops took the exact clock; the clock thread woke %llu times",
                 all, secs, d[0], d[1], d[2], on > 0 ? "served from the shared clock" : "every read from the timer register (RT64_FASTCLOCK=0)", e - le, w - lw);
    for (int i = 0; i < 3; i++) l[i] = r[i];
    le = e; lw = w;
}
uint64_t rt_rdtsc(void) { return rt64_game_ns(0, __builtin_return_address(0)); }   /* a 1 GHz counter is close enough */

/* -------------------------------------------------------------- trace */
static __thread uint64_t t_ring[64]; static __thread unsigned t_ring_n;
void rt64_enter(uint64_t va) { t_ring[t_ring_n++ & 63] = va; }
void rt64_dump_trace(void) {
    if (!t_ring_n) return;
    char b[64 * 13 + 1]; size_t k = 0;
    unsigned n = t_ring_n < 64 ? t_ring_n : 64;
    for (unsigned i = t_ring_n - n; i < t_ring_n; i++) k += (size_t)snprintf(b + k, sizeof b - k, " %llx", (unsigned long long)t_ring[i & 63]);
    rt64_log("last functions entered (oldest first):%s", b);
}

/* -------------------------------------------------------------- log */
static FILE *g_logf;
static pthread_mutex_t g_log_lock = PTHREAD_MUTEX_INITIALIZER;
void rt64_log(const char *fmt, ...) {
    char b[1024]; va_list a; va_start(a, fmt); vsnprintf(b, sizeof b, fmt, a); va_end(a);
    pthread_mutex_lock(&g_log_lock);
    /* (Re)open when RT64_LOG appears: shim tables register (and may log) from library constructors,
     * before SDL_main has set the path; those early lines go to stderr, everything after to the file. */
    if (!g_logf || g_logf == stderr) {
        const char *p = getenv("RT64_LOG");
        FILE *f = p ? fopen(p, "a") : NULL;
        g_logf = f ? f : stderr;
    }
    fprintf(g_logf, "[rt64] %s\n", b); fflush(g_logf);
    pthread_mutex_unlock(&g_log_lock);
}
int rt64_log_fd(void) { return g_logf ? fileno(g_logf) : 2; }   /* for the crash handler */
/* win64_shim.h entry points. Weak: the kernel32 module's definitions (k32_sys.c) win when it is linked;
 * the last error then lives in its per-thread slot, which the core's GetLastError reads (threads.c). */
__attribute__((weak)) void w64_log(const char *fmt, ...) {
    char b[1024]; va_list a; va_start(a, fmt); vsnprintf(b, sizeof b, fmt, a); va_end(a);
    rt64_log("%s", b);
}
__attribute__((weak)) void w64_set_last_error(DWORD e) {
    RtThread *t = rt64_thread_current();
    if (t) *(uint32_t *)(t->teb + TEB_LAST_ERROR) = e;
}

/* ------------------------------------------------------- core tables */
extern const W64Shim w64_vreg_shims[] __attribute__((weak));
extern const W64Shim w64_win_stub_shims[] __attribute__((weak));
extern const W64Shim w64_bink_shims[] __attribute__((weak));
extern const W64Shim w64_steam_shims[] __attribute__((weak));
extern const W64Shim w64_d3d12_shims[] __attribute__((weak));
extern const W64Shim w64_vendor_shims[] __attribute__((weak));
extern const W64Shim w64_net_shims[] __attribute__((weak));
extern const W64Shim rt64_core_shims[], rt64_heap_shims[], rt64_virt_shims[], rt64_module_shims[],
                     rt64_thread_shims[], rt64_fallback_shims[];
void rt64_shims_init(void) {
    rt64_register_shims(w64_vreg_shims, RT64_PRIO_REAL);
    rt64_register_shims(w64_win_stub_shims, RT64_PRIO_STUB);
    rt64_register_shims(w64_bink_shims, RT64_PRIO_STUB);
    rt64_register_shims(w64_steam_shims, RT64_PRIO_STUB);
    if (w64_d3d12_shims) rt64_register_shims(w64_d3d12_shims, RT64_PRIO_STUB);
    rt64_register_shims(w64_vendor_shims, RT64_PRIO_STUB);
    rt64_register_shims(w64_net_shims, RT64_PRIO_STUB);
    rt64_register_shims(rt64_core_shims, RT64_PRIO_CORE);
    rt64_register_shims(rt64_heap_shims, RT64_PRIO_CORE);
    rt64_register_shims(rt64_virt_shims, RT64_PRIO_CORE);
    rt64_register_shims(rt64_module_shims, RT64_PRIO_CORE);
    rt64_register_shims(rt64_thread_shims, RT64_PRIO_OWNER);   /* last error, thread/process ids, TLS/FLS, exit: TEB-based */
    rt64_register_shims(rt64_fallback_shims, RT64_PRIO_FALLBACK);
}
