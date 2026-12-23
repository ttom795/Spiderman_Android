/* System information and small process-level calls: CPU topology (the phone's
 * real big/little cores), memory status (device RAM), Windows version
 * 10.0.19045 everywhere (GetVersionEx, RtlGetVersion, VerifyVersionInfo,
 * version.dll on system modules; vreg.c reports the same in the registry),
 * computer/user names, startup info, unhandled-exception filter, and the
 * STUB-SUCCEED / STUB-FAIL calls of kernel32, advapi32 and shell32 that belong
 * to this layer (IMPORTS.md).
 *
 * Shim registration: every k32 table is registered with the core from the
 * constructor at the bottom (rt64_register_shims is weak, so host tests link
 * without the core). */
#define K32_INTERNAL
#include "k32.h"
#include "rt64.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <sched.h>
#include <stdatomic.h>
#include <sys/sysinfo.h>

#define WIN_MAJOR 10u
#define WIN_MINOR 0u
#define WIN_BUILD 19045u
#define WIN_UBR   3803u

void (*k32_local_free)(void *) = free;

/* ---------------------------------------------------------------- CPUs */
/* Cores grouped by max frequency: the fastest group is reported as efficiency
 * class 1 (performance) and the rest as class 0, which is how Windows
 * describes hybrid CPUs and how the game sizes its job threads. */
static DWORD g_ncpu;
static uint32_t g_maxfreq[64];
static int g_freq_known;
static void cpu_scan(void) {
    if (g_ncpu) return;
    long n = sysconf(_SC_NPROCESSORS_CONF);
    g_ncpu = n > 0 ? (DWORD)(n > 64 ? 64 : n) : 1;
    for (DWORD i = 0; i < g_ncpu; i++) {
        char p[128]; snprintf(p, sizeof p, "/sys/devices/system/cpu/cpu%u/cpufreq/cpuinfo_max_freq", i);
        FILE *f = fopen(p, "r");
        if (f) { unsigned v = 0; if (fscanf(f, "%u", &v) == 1) { g_maxfreq[i] = v; g_freq_known = 1; } fclose(f); }
    }
}
DWORD k32_ncpu(void) { cpu_scan(); return g_ncpu; }
static int eff_class(DWORD i) {
    if (!g_freq_known) return 0;
    /* 0.1.107: every core faster than the slowest cluster is a performance core. The old rule (within 10%
     * of the fastest) left only the lone prime core on 1+3+4 chips (SM7635: 2.7 + 3x2.4 + 4x1.8 GHz), so
     * the main, render, submit and present threads all shared one core. */
    uint32_t top = 0, low = ~0u;
    for (DWORD k = 0; k < g_ncpu; k++) { if (g_maxfreq[k] > top) top = g_maxfreq[k]; if (g_maxfreq[k] && g_maxfreq[k] < low) low = g_maxfreq[k]; }
    if (low >= top * 9 / 10) return g_maxfreq[i] >= top * 9 / 10;   /* all alike */
    return g_maxfreq[i] > low + (top - low) / 10;
}
/* The threads that set the frame rate stay on the performance cores (cpu4-7 on the SM6125); every other
 * thread is left to Android. Called from the thread itself: the main game thread before the entry point,
 * the threads that submit GPU work (ExecuteCommandLists) and present. Once per thread. */
/* 0.1.139: what a clock read costs on a fast core, once. The SM6125's fast cores are Cortex-A73s, whose timer
 * erratum (858921) makes Linux read the clock through the kernel; the game reads the clock at 1,315 places. */
static void clock_cost(void) {
    uint64_t rt64_mono_ns(void);
    struct timespec a, b, t; volatile uint64_t sink = 0;
    clock_gettime(CLOCK_MONOTONIC, &a);
    for (int i = 0; i < 2000; i++) { clock_gettime(CLOCK_MONOTONIC, &t); sink += (uint64_t)t.tv_nsec; }
    clock_gettime(CLOCK_MONOTONIC, &b);
    double gt = ((b.tv_sec - a.tv_sec) * 1e9 + (b.tv_nsec - a.tv_nsec)) / 2000.0;
    clock_gettime(CLOCK_MONOTONIC, &a);
    for (int i = 0; i < 2000; i++) sink += rt64_mono_ns();
    clock_gettime(CLOCK_MONOTONIC, &b);
    double ct = ((b.tv_sec - a.tv_sec) * 1e9 + (b.tv_nsec - a.tv_nsec)) / 2000.0;
    clock_gettime(CLOCK_MONOTONIC, &a);
    for (int i = 0; i < 2000; i++) { clock_gettime(CLOCK_MONOTONIC_COARSE, &t); sink += (uint64_t)t.tv_nsec; }
    clock_gettime(CLOCK_MONOTONIC, &b);
    double co = ((b.tv_sec - a.tv_sec) * 1e9 + (b.tv_nsec - a.tv_nsec)) / 2000.0;
    /* 0.1.140: the game's reads now go to the shared clock (core/dispatch.c rt64_game_ns) */
    uint64_t rt64_game_ns(int kind, const void *site);
    sink += rt64_game_ns(1, &a);                          /* starts its thread */
    clock_gettime(CLOCK_MONOTONIC, &a);
    for (int i = 0; i < 2000; i++) sink += rt64_game_ns(1, (const char *)&t + (i & 1));
    clock_gettime(CLOCK_MONOTONIC, &b);
    double sh = ((b.tv_sec - a.tv_sec) * 1e9 + (b.tv_nsec - a.tv_nsec)) / 2000.0;
    rt64_log("cpu: one clock read on core %d costs %.0f ns (clock_gettime), %.0f ns (timer register), %.0f ns (coarse clock), %.0f ns (the shared clock the game's rdtsc and QueryPerformanceCounter now read)",
             sched_getcpu(), gt, ct, co, sh);
}
void rt64_pin_fast(const char *who) {
    static __thread int done;
    static int said;
    static _Atomic int pinned;
    if (done) return;
    done = 1;
    /* 0.1.137: the main game thread and the render thread also get their storage waits sampled (core/waitsamp.c) */
    if (!strcmp(who, "main game") || !strcmp(who, "render")) { void rt64_ws_add(const char *); rt64_ws_add(who); }
    if (atomic_fetch_add(&pinned, 1) >= 5) return;     /* main, the game's render thread, 2 submit threads, present (0.1.79) */
    cpu_scan();
    if (!g_freq_known) return;
    cpu_set_t cs; CPU_ZERO(&cs);
    int n = 0, slow = 0;
    for (DWORD i = 0; i < g_ncpu && i < CPU_SETSIZE; i++) { if (eff_class(i)) { CPU_SET(i, &cs); n++; } else slow++; }
    if (!n || !slow) return;                           /* all cores alike: nothing to choose */
    int r = sched_setaffinity(0, sizeof cs, &cs);
    if (said++ < 6) rt64_log("cpu: %s thread (%d) on the %d fast cores%s", who, (int)gettid(), n, r ? " (refused)" : "");
    if (!strcmp(who, "main game")) clock_cost();
}
DWORD w64_GetCurrentProcessorNumber(void) { int c = sched_getcpu(); return c < 0 ? 0 : (DWORD)c; }
void w64_GetCurrentProcessorNumberEx(void *pn) { uint8_t b[4] = { 0, (uint8_t)w64_GetCurrentProcessorNumber(), 0, 0 }; memcpy(pn, b, 4); }
DWORD w64_GetActiveProcessorCount(uint16_t group) { return group == 0 || group == 0xFFFF ? k32_ncpu() : 0; }
DWORD w64_GetMaximumProcessorCount(uint16_t group) { return w64_GetActiveProcessorCount(group); }
uint16_t w64_GetActiveProcessorGroupCount(void) { return 1; }

/* SYSTEM_LOGICAL_PROCESSOR_INFORMATION (32 bytes on x64): one core record per CPU,
 * one package, one L1d/L2 cache record per core and an L3. */
typedef struct { uint64_t mask; uint32_t rel; uint32_t pad; uint8_t u[16]; } SLPI;
enum { RelationProcessorCore = 0, RelationNumaNode = 1, RelationCache = 2, RelationProcessorPackage = 3, RelationGroup = 4, RelationAll = 0xFFFF };
static int build_slpi(SLPI *o, int cap) {
    int k = 0; DWORD n = k32_ncpu(); uint64_t all = n >= 64 ? ~0ull : (1ull << n) - 1;
#define ADD(m, r) do { if (k < cap) { memset(&o[k], 0, sizeof o[k]); o[k].mask = (m); o[k].rel = (r); } k++; } while (0)
    for (DWORD i = 0; i < n; i++) { ADD(1ull << i, RelationProcessorCore); if (k <= cap) o[k - 1].u[0] = 0; }
    for (DWORD i = 0; i < n; i++) {                 /* L1 data 64 KB, L2 512 KB per core */
        ADD(1ull << i, RelationCache); if (k <= cap) { o[k-1].u[0] = 1; o[k-1].u[1] = 8; uint16_t ls = 64; uint32_t sz = 65536; memcpy(o[k-1].u + 2, &ls, 2); memcpy(o[k-1].u + 4, &sz, 4); o[k-1].u[8] = 3; }
        ADD(1ull << i, RelationCache); if (k <= cap) { o[k-1].u[0] = 2; o[k-1].u[1] = 8; uint16_t ls = 64; uint32_t sz = 524288; memcpy(o[k-1].u + 2, &ls, 2); memcpy(o[k-1].u + 4, &sz, 4); o[k-1].u[8] = 0; }
    }
    ADD(all, RelationCache); if (k <= cap) { o[k-1].u[0] = 3; o[k-1].u[1] = 16; uint16_t ls = 64; uint32_t sz = 4u << 20; memcpy(o[k-1].u + 2, &ls, 2); memcpy(o[k-1].u + 4, &sz, 4); }
    ADD(all, RelationProcessorPackage);
    ADD(all, RelationNumaNode);
#undef ADD
    return k;
}
BOOL w64_GetLogicalProcessorInformation(SLPI *buf, DWORD *len) {
    if (!len) { K32_ERR(ERROR_INVALID_PARAMETER); return FALSE; }
    int need = build_slpi(NULL, 0);
    if (!buf || *len < need * sizeof(SLPI)) { *len = need * (DWORD)sizeof(SLPI); K32_ERR(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    build_slpi(buf, need); *len = need * (DWORD)sizeof(SLPI); return TRUE;
}
/* SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX: variable-size records */
static size_t put_ex(uint8_t *o, size_t cap, size_t at, uint32_t rel, const uint8_t *body, uint32_t blen) {
    uint32_t size = 8 + blen;
    if (o && at + size <= cap) { memcpy(o + at, &rel, 4); memcpy(o + at + 4, &size, 4); memcpy(o + at + 8, body, blen); }
    return at + size;
}
static size_t build_slpi_ex(uint32_t want, uint8_t *o, size_t cap) {
    size_t at = 0; DWORD n = k32_ncpu(); uint64_t all = n >= 64 ? ~0ull : (1ull << n) - 1;
    uint8_t b[80];
    if (want == RelationProcessorCore || want == RelationAll)
        for (DWORD i = 0; i < n; i++) {             /* PROCESSOR_RELATIONSHIP: Flags, EfficiencyClass, Reserved[20], GroupCount, GROUP_AFFINITY[1] */
            memset(b, 0, sizeof b); b[1] = (uint8_t)eff_class(i); uint16_t gc = 1; memcpy(b + 22, &gc, 2);
            uint64_t m = 1ull << i; memcpy(b + 24, &m, 8);
            at = put_ex(o, cap, at, RelationProcessorCore, b, 40);
        }
    if (want == RelationCache || want == RelationAll)
        for (int lvl = 1; lvl <= 3; lvl++) for (DWORD i = 0; i < (lvl == 3 ? 1u : n); i++) {
            /* CACHE_RELATIONSHIP: Level, Associativity, LineSize(2), CacheSize(4), Type(4), Reserved[18], GroupCount(2), GROUP_AFFINITY */
            memset(b, 0, sizeof b); b[0] = (uint8_t)lvl; b[1] = lvl == 3 ? 16 : 8; uint16_t ls = 64; memcpy(b + 2, &ls, 2);
            uint32_t sz = lvl == 1 ? 65536 : lvl == 2 ? 524288 : 4u << 20; memcpy(b + 4, &sz, 4);
            uint32_t ty = lvl == 1 ? 2 /* data */ : 0 /* unified */; memcpy(b + 8, &ty, 4);
            uint16_t gc = 1; memcpy(b + 30, &gc, 2);
            uint64_t m = lvl == 3 ? all : 1ull << i; memcpy(b + 32, &m, 8);
            at = put_ex(o, cap, at, RelationCache, b, 48);
        }
    if (want == RelationProcessorPackage || want == RelationAll) {
        memset(b, 0, sizeof b); uint16_t gc = 1; memcpy(b + 22, &gc, 2); memcpy(b + 24, &all, 8);
        at = put_ex(o, cap, at, RelationProcessorPackage, b, 40);
    }
    if (want == RelationNumaNode || want == RelationAll) {
        memset(b, 0, sizeof b); uint16_t gc = 1; memcpy(b + 18, &gc, 2); memcpy(b + 24, &all, 8);   /* NUMA_NODE_RELATIONSHIP */
        at = put_ex(o, cap, at, RelationNumaNode, b, 40);
    }
    if (want == RelationGroup || want == RelationAll) {
        /* GROUP_RELATIONSHIP: MaximumGroupCount, ActiveGroupCount, Reserved[20], PROCESSOR_GROUP_INFO{MaxProc, ActiveProc, Reserved[38], ActiveMask} */
        memset(b, 0, sizeof b); uint16_t one = 1; memcpy(b, &one, 2); memcpy(b + 2, &one, 2);
        b[24] = (uint8_t)n; b[25] = (uint8_t)n; memcpy(b + 64, &all, 8);
        at = put_ex(o, cap, at, RelationGroup, b, 72);
    }
    return at;
}
BOOL w64_GetLogicalProcessorInformationEx(DWORD rel, uint8_t *buf, DWORD *len) {
    if (!len) { K32_ERR(ERROR_INVALID_PARAMETER); return FALSE; }
    size_t need = build_slpi_ex(rel, NULL, 0);
    if (!need) { K32_ERR(ERROR_INVALID_PARAMETER); return FALSE; }
    if (!buf || *len < need) { *len = (DWORD)need; K32_ERR(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    build_slpi_ex(rel, buf, need); *len = (DWORD)need; return TRUE;
}
/* What the lifter's CPUID reports (SSE through SSE4.1, no AVX). */
BOOL w64_IsProcessorFeaturePresent(DWORD f) {
    switch (f) {
    case 2: case 3: case 6: case 7: case 8: case 10: case 12: case 13: case 17: case 20: case 36: case 37: case 38: return TRUE;
    /* 0..1 FP errata/emulated, 39 AVX, 40 AVX2, 41 AVX512 */
    }
    return FALSE;
}

/* ---------------------------------------------------------------- memory */
static uint64_t ram_total(void) {
    { const char *e = getenv("RT64_RAM_MB"); if (e && atoi(e) > 0) return (uint64_t)atoi(e) << 20; }   /* 0.1.106: memory budget */
    struct sysinfo si; if (sysinfo(&si) == 0) return (uint64_t)si.totalram * si.mem_unit;
    return 4ull << 30;
}
static uint64_t ram_avail_real(void) {
    FILE *f = fopen("/proc/meminfo", "r"); char l[128]; uint64_t kb = 0;
    if (f) { while (fgets(l, sizeof l, f)) if (sscanf(l, "MemAvailable: %llu kB", (unsigned long long *)&kb) == 1) break; fclose(f); }
    if (kb) return kb * 1024;
    struct sysinfo si; if (sysinfo(&si) == 0) return (uint64_t)si.freeram * si.mem_unit;
    return 1ull << 30;
}
/* 0.1.140 (TJ: use the set RAM regardless of hardware): free RAM never above the planned total, so a phone
 * with more RAM than the memory budget (RT64_RAM_MB) does not show the game more room. */
static uint64_t ram_avail(void) { uint64_t a = ram_avail_real(), t = ram_total(); return a < t ? a : t; }
typedef struct { DWORD dwLength, dwMemoryLoad; uint64_t ullTotalPhys, ullAvailPhys, ullTotalPageFile, ullAvailPageFile,
                 ullTotalVirtual, ullAvailVirtual, ullAvailExtendedVirtual; } MEMORYSTATUSEX;
BOOL w64_GlobalMemoryStatusEx(MEMORYSTATUSEX *m) {
    if (!m || m->dwLength != sizeof *m) { K32_ERR(ERROR_INVALID_PARAMETER); return FALSE; }
    uint64_t t = ram_total(), a = ram_avail();
    m->dwMemoryLoad = t ? (DWORD)((t - a) * 100 / t) : 0;
    m->ullTotalPhys = t; m->ullAvailPhys = a;
    m->ullTotalPageFile = t + (2ull << 30); m->ullAvailPageFile = a + (2ull << 30);   /* Android zram/swap is not a page file; a small margin */
    m->ullTotalVirtual = 0x7FFFFFFE0000ull; m->ullAvailVirtual = 0x7FF000000000ull; m->ullAvailExtendedVirtual = 0;
    return TRUE;
}
typedef struct { DWORD dwLength, dwMemoryLoad; uint64_t dwTotalPhys, dwAvailPhys, dwTotalPageFile, dwAvailPageFile, dwTotalVirtual, dwAvailVirtual; } MEMORYSTATUS;
void w64_GlobalMemoryStatus(MEMORYSTATUS *m) {
    MEMORYSTATUSEX x = { .dwLength = sizeof x }; w64_GlobalMemoryStatusEx(&x);
    m->dwLength = sizeof *m; m->dwMemoryLoad = x.dwMemoryLoad; m->dwTotalPhys = x.ullTotalPhys; m->dwAvailPhys = x.ullAvailPhys;
    m->dwTotalPageFile = x.ullTotalPageFile; m->dwAvailPageFile = x.ullAvailPageFile; m->dwTotalVirtual = x.ullTotalVirtual; m->dwAvailVirtual = x.ullAvailVirtual;
}
BOOL w64_GetPhysicallyInstalledSystemMemory(uint64_t *kb) {
    if (!kb) { K32_ERR(ERROR_INVALID_PARAMETER); return FALSE; }
    *kb = ram_total() / 1024; return TRUE;
}
/* PROCESS_MEMORY_COUNTERS(_EX): cb, PageFaultCount, then SIZE_Ts */
BOOL w64_K32GetProcessMemoryInfo(HANDLE proc, uint8_t *pmc, DWORD cb) {
    (void)proc; if (!pmc || cb < 72) { K32_ERR(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    unsigned long long size = 0, rss = 0; FILE *f = fopen("/proc/self/statm", "r");
    if (f) { if (fscanf(f, "%llu %llu", &size, &rss) != 2) size = rss = 0; fclose(f); }
    uint64_t pg = (uint64_t)sysconf(_SC_PAGESIZE), ws = rss * pg, priv = size * pg;
    memset(pmc, 0, cb); memcpy(pmc, &cb, 4);
    uint64_t v[9] = { ws, ws, ws, ws, 0, 0, priv, priv, priv };   /* Peak/WorkingSet, quota pools, PagefileUsage, PeakPagefileUsage, (PrivateUsage) */
    v[2] = v[3] = 0;                                               /* QuotaPeakPagedPoolUsage, QuotaPagedPoolUsage */
    memcpy(pmc + 8, v, cb >= 80 ? 72 : 64);
    return TRUE;
}

/* ---------------------------------------------------------------- version */
typedef struct { DWORD size, major, minor, build, platform; WCHAR csd[128]; uint16_t spmaj, spmin, suite; uint8_t type, res; } OSVERSIONINFOEXW;
static void fill_ver(OSVERSIONINFOEXW *v, int ex) {
    v->major = WIN_MAJOR; v->minor = WIN_MINOR; v->build = WIN_BUILD; v->platform = 2; memset(v->csd, 0, sizeof v->csd);
    if (ex) { v->spmaj = v->spmin = 0; v->suite = 0x100 /* VER_SUITE_SINGLEUSERTS */; v->type = 1 /* VER_NT_WORKSTATION */; v->res = 0; }
}
BOOL w64_GetVersionExW(OSVERSIONINFOEXW *v) {
    if (!v || (v->size != 276 && v->size != 284)) { K32_ERR(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    fill_ver(v, v->size == 284); return TRUE;
}
BOOL w64_GetVersionExA(uint8_t *v) {   /* OSVERSIONINFOA: 5 DWORDs + char[128] (+ EX tail) */
    DWORD sz; if (!v) return FALSE; memcpy(&sz, v, 4);
    if (sz != 148 && sz != 156) { K32_ERR(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    DWORD d[4] = { WIN_MAJOR, WIN_MINOR, WIN_BUILD, 2 }; memcpy(v + 4, d, 16); memset(v + 20, 0, 128);
    if (sz == 156) { memset(v + 148, 0, 8); uint16_t suite = 0x100; memcpy(v + 152, &suite, 2); v[154] = 1; }
    return TRUE;
}
DWORD w64_GetVersion(void) { return (WIN_BUILD << 16) | (WIN_MINOR << 8) | WIN_MAJOR; }
LONG w64_RtlGetVersion(OSVERSIONINFOEXW *v) { if (!v) return (LONG)0xC000000Du; fill_ver(v, v->size == 284); return 0; }
void w64_RtlGetNtVersionNumbers(DWORD *maj, DWORD *min, DWORD *build) {
    if (maj) *maj = WIN_MAJOR; if (min) *min = WIN_MINOR; if (build) *build = WIN_BUILD | 0xF0000000u;
}
/* VerSetConditionMask: 3 bits per type (VER_MINORVERSION=1 ... VER_PRODUCT_TYPE=0x80) */
uint64_t w64_VerSetConditionMask(uint64_t mask, DWORD type, uint8_t cond) {
    if (!type) return mask;
    for (int i = 0; i < 8; i++) if (type & (1u << i)) { mask &= ~(7ull << (i * 3)); mask |= (uint64_t)(cond & 7) << (i * 3); }
    return mask;
}
static int ver_cmp(uint64_t have, uint64_t want, int cond) {
    switch (cond) { case 1: return have == want; case 2: return have > want; case 3: return have >= want; case 4: return have < want; case 5: return have <= want; }
    return 1;
}
BOOL w64_VerifyVersionInfoW(OSVERSIONINFOEXW *v, DWORD type, uint64_t mask) {
    if (!v || !type) { K32_ERR(ERROR_INVALID_PARAMETER); return FALSE; }
    OSVERSIONINFOEXW me = { .size = 284 }; fill_ver(&me, 1);
    /* major/minor/sp are compared together (as Windows does) when several are asked */
    if (type & (2 | 1 | 0x20 | 0x10)) {
        int c = (int)((mask >> (type & 2 ? 3 : type & 1 ? 0 : type & 0x20 ? 15 : 12)) & 7);
        uint64_t have = (uint64_t)me.major << 48 | (uint64_t)me.minor << 32 | (uint64_t)me.spmaj << 16 | me.spmin;
        uint64_t want = (uint64_t)(type & 2 ? v->major : me.major) << 48 | (uint64_t)(type & 1 ? v->minor : (type & 2 ? 0 : me.minor)) << 32 |
                        (uint64_t)(type & 0x20 ? v->spmaj : 0) << 16 | (type & 0x10 ? v->spmin : 0);
        if (!ver_cmp(have, want, c)) { K32_ERR(1150 /* ERROR_OLD_WIN_VERSION */); return FALSE; }
    }
    if ((type & 4) && !ver_cmp(me.build, v->build, (int)((mask >> 6) & 7))) { K32_ERR(1150); return FALSE; }
    if ((type & 0x80) && !ver_cmp(me.type, v->type, (int)((mask >> 21) & 7))) { K32_ERR(1150); return FALSE; }
    return TRUE;
}
LONG w64_RtlVerifyVersionInfo(OSVERSIONINFOEXW *v, DWORD type, uint64_t mask) { return w64_VerifyVersionInfoW(v, type, mask) ? 0 : (LONG)0xC0000059u; }

/* version.dll on system modules (kernel32.dll, ntdll.dll, ...): a blob we lay
 * out ourselves; VerQueryValueW returns pointers into the caller's copy of it. */
typedef struct { DWORD sig, strucver, fvMS, fvLS, pvMS, pvLS, flagsmask, flags, os, type, subtype, dateMS, dateLS; } VS_FIXEDFILEINFO;
typedef struct { char magic[4]; DWORD size; VS_FIXEDFILEINFO fixed; uint16_t trans[2]; WCHAR filever[40], prodver[40], prodname[48], company[40]; } VerBlob;
static int is_system_module(const char *n) {
    const char *b = strrchr(n, '\\'); b = b ? b + 1 : n; const char *s = strrchr(b, '/'); b = s ? s + 1 : b;
    static const char *const SYS[] = { "kernel32.dll", "kernelbase.dll", "ntdll.dll", "user32.dll", "gdi32.dll", "advapi32.dll",
                                       "d3d11.dll", "dxgi.dll", "version.dll", "shell32.dll", "ole32.dll", "xinput1_4.dll", "xaudio2_9.dll" };
    for (unsigned i = 0; i < sizeof SYS / sizeof *SYS; i++) if (!strcasecmp(b, SYS[i])) return 1;
    return 0;
}

/* The game's own exe has a real VS_VERSIONINFO resource, mapped with the image: the game reads its
 * version from it at start-up and quits when that fails. Found by walking the image's resource
 * directory (RT_VERSION = 16, first name, first language). */
static const uint8_t *exe_version_block(DWORD *size) {
    const uint8_t *b = (const uint8_t *)(uintptr_t)rt64_image.base;
    if (!b) return NULL;
    uint32_t pe = *(const uint32_t *)(b + 0x3C); const uint8_t *oh = b + pe + 24;
    uint32_t rva = *(const uint32_t *)(oh + 112 + 2 * 8);              /* data directory 2: resources */
    if (!rva) return NULL;
    const uint8_t *root = b + rva, *dir = root;
    for (int level = 0; level < 3; level++) {
        uint16_t nn = *(const uint16_t *)(dir + 12), ni = *(const uint16_t *)(dir + 14);
        const uint32_t *e = (const uint32_t *)(dir + 16), *pick = NULL;
        for (unsigned i = 0; i < (unsigned)nn + ni; i++)
            if (level > 0 || (!(e[2 * i] & 0x80000000u) && e[2 * i] == 16)) { pick = e + 2 * i; break; }
        if (!pick) return NULL;
        if (!(pick[1] & 0x80000000u)) { dir = root + pick[1]; break; }     /* data entry */
        dir = root + (pick[1] & 0x7FFFFFFFu);
    }
    if (*(const uint16_t *)(dir + 12) || *(const uint16_t *)(dir + 14)) return NULL;   /* still a directory */
    uint32_t drva = *(const uint32_t *)dir; *size = *(const uint32_t *)(dir + 4);
    return b + drva;
}
static int is_game_exe(const char *n) {
    const char *b = strrchr(n, '\\'); b = b ? b + 1 : n; const char *s = strrchr(b, '/'); b = s ? s + 1 : b;
    const char *g = rt64_image.path ? strrchr(rt64_image.path, '/') : NULL; g = g ? g + 1 : "Spider-Man.exe";
    return !strcasecmp(b, g);
}
/* VerQueryValue over a real VS_VERSIONINFO block: nodes are {WORD len, WORD vlen, WORD type, WCHAR key[], pad, value, pad, children}. */
static const uint8_t *vnode_value(const uint8_t *n, const uint8_t **kid, const uint8_t **end) {
    uint16_t len = *(const uint16_t *)n; const uint16_t *k = (const uint16_t *)(n + 6);
    while (*k) k++;
    const uint8_t *v = (const uint8_t *)(k + 1); v = n + (((v - n) + 3) & ~3);
    uint16_t vlen = *(const uint16_t *)(n + 2), type = *(const uint16_t *)(n + 4);
    const uint8_t *c = v + (type ? vlen * 2 : vlen); c = n + (((c - n) + 3) & ~3);
    *kid = c; *end = n + len; return v;
}
static int vkey_eq(const uint8_t *n, const char *key, size_t kl) {
    const uint16_t *k = (const uint16_t *)(n + 6); size_t i = 0;
    for (; k[i] && i < kl; i++) if (tolower(k[i] & 0xFF) != tolower((unsigned char)key[i]) || k[i] > 0x7F) return 0;
    return !k[i] && i == kl;
}
static BOOL ver_query_real(const uint8_t *root, const char *sub, void **out, UINT *len) {
    const uint8_t *n = root, *kid, *end;
    const uint8_t *v = vnode_value(n, &kid, &end);
    const char *p = sub;
    while (*p == '\\') p++;
    while (*p) {
        const char *q = strchr(p, '\\'); size_t kl = q ? (size_t)(q - p) : strlen(p);
        const uint8_t *c = kid, *found = NULL;
        while (c + 6 < end) {
            uint16_t cl = *(const uint16_t *)c; if (!cl) break;
            if (vkey_eq(c, p, kl)) { found = c; break; }
            c += (cl + 3) & ~3;
        }
        if (!found) { if (len) *len = 0; K32_ERR(1813); return FALSE; }
        n = found; v = vnode_value(n, &kid, &end);
        p += kl; while (*p == '\\') p++;
    }
    *out = (void *)v;
    if (len) { uint16_t vl = *(const uint16_t *)(n + 2); *len = vl; }
    return TRUE;
}
DWORD w64_GetFileVersionInfoSizeW(LPCWSTR name, DWORD *handle) {
    char n[1024]; if (handle) *handle = 0;
    if (!name) { K32_ERR(ERROR_INVALID_PARAMETER); return 0; }
    k32_w_to_utf8(name, n, sizeof n);
    if (is_game_exe(n)) { DWORD sz = 0; if (exe_version_block(&sz)) return sz; }
    if (!is_system_module(n)) { K32_ERR(1813 /* ERROR_RESOURCE_TYPE_NOT_FOUND */); return 0; }
    return sizeof(VerBlob);
}
DWORD w64_GetFileVersionInfoSizeA(LPCSTR name, DWORD *handle) {
    if (handle) *handle = 0;
    if (name && is_game_exe(name)) { DWORD sz = 0; if (exe_version_block(&sz)) return sz; }
    if (!name || !is_system_module(name)) { K32_ERR(1813); return 0; } return sizeof(VerBlob);
}
static BOOL ver_fill(const char *n, DWORD len, void *data) {
    if (data && is_game_exe(n)) {
        DWORD sz = 0; const uint8_t *vb = exe_version_block(&sz);
        if (vb) { memcpy(data, vb, len < sz ? len : sz); return TRUE; }
    }
    if (!data || len < sizeof(VerBlob) || !is_system_module(n)) { K32_ERR(len < sizeof(VerBlob) ? ERROR_INSUFFICIENT_BUFFER : 1813); return FALSE; }
    VerBlob *b = data; memset(b, 0, sizeof *b); memcpy(b->magic, "K32V", 4); b->size = sizeof *b;
    b->fixed = (VS_FIXEDFILEINFO){ 0xFEEF04BDu, 0x10000u, WIN_MAJOR << 16 | WIN_MINOR, WIN_BUILD << 16 | WIN_UBR,
                                   WIN_MAJOR << 16 | WIN_MINOR, WIN_BUILD << 16 | WIN_UBR, 0x3F, 0, 0x40004u, 2, 0, 0, 0 };
    b->trans[0] = 0x0409; b->trans[1] = 0x04B0;
    char v[40]; snprintf(v, sizeof v, "%u.%u.%u.%u", WIN_MAJOR, WIN_MINOR, WIN_BUILD, WIN_UBR);
    k32_utf8_to_w(v, b->filever, 40); k32_utf8_to_w(v, b->prodver, 40);
    k32_utf8_to_w("Microsoft\xC2\xAE Windows\xC2\xAE Operating System", b->prodname, 48);
    k32_utf8_to_w("Microsoft Corporation", b->company, 40);
    return TRUE;
}
BOOL w64_GetFileVersionInfoW(LPCWSTR name, DWORD h, DWORD len, void *data) {
    (void)h; char n[1024]; if (!name) { K32_ERR(ERROR_INVALID_PARAMETER); return FALSE; } k32_w_to_utf8(name, n, sizeof n); return ver_fill(n, len, data);
}
BOOL w64_GetFileVersionInfoA(LPCSTR name, DWORD h, DWORD len, void *data) { (void)h; if (!name) return FALSE; return ver_fill(name, len, data); }
BOOL w64_GetFileVersionInfoExW(DWORD fl, LPCWSTR name, DWORD h, DWORD len, void *data) { (void)fl; return w64_GetFileVersionInfoW(name, h, len, data); }
DWORD w64_GetFileVersionInfoSizeExW(DWORD fl, LPCWSTR name, DWORD *h) { (void)fl; return w64_GetFileVersionInfoSizeW(name, h); }
static BOOL ver_query(void *data, const char *sub, void **out, UINT *len) {
    VerBlob *b = data;
    if (b && out && memcmp(b->magic, "K32V", 4) && *(const uint16_t *)data >= 6) return ver_query_real(data, sub, out, len);
    if (!b || memcmp(b->magic, "K32V", 4) || !out) { K32_ERR(ERROR_INVALID_PARAMETER); return FALSE; }
    if (!strcmp(sub, "\\") || !sub[0]) { *out = &b->fixed; if (len) *len = sizeof b->fixed; return TRUE; }
    if (!strcasecmp(sub, "\\VarFileInfo\\Translation")) { *out = b->trans; if (len) *len = 4; return TRUE; }
    const char *last = strrchr(sub, '\\');
    if (!strncasecmp(sub, "\\StringFileInfo\\", 16) && last) {
        WCHAR *s = !strcasecmp(last + 1, "FileVersion") ? b->filever : !strcasecmp(last + 1, "ProductVersion") ? b->prodver :
                   !strcasecmp(last + 1, "ProductName") ? b->prodname : !strcasecmp(last + 1, "CompanyName") ? b->company : NULL;
        if (s) { *out = s; if (len) { UINT n = 0; while (s[n]) n++; *len = n + 1; } return TRUE; }
    }
    if (len) *len = 0;
    return FALSE;
}
BOOL w64_VerQueryValueW(void *data, LPCWSTR sub, void **out, UINT *len) { char s[256]; if (!sub) return FALSE; k32_w_to_utf8(sub, s, sizeof s); return ver_query(data, s, out, len); }
BOOL w64_VerQueryValueA(void *data, LPCSTR sub, void **out, UINT *len) { return sub ? ver_query(data, sub, out, len) : FALSE; }

/* ---------------------------------------------------------------- names */
static BOOL name_w(const char *v, WCHAR *buf, DWORD *size, int count_nul_on_ok) {
    if (!size) { K32_ERR(ERROR_INVALID_PARAMETER); return FALSE; }
    DWORD need = (DWORD)strlen(v) + 1;
    if (!buf || *size < need) { *size = need; K32_ERR(count_nul_on_ok ? ERROR_INSUFFICIENT_BUFFER : 111 /* ERROR_BUFFER_OVERFLOW */); return FALSE; }
    k32_utf8_to_w(v, buf, *size); *size = count_nul_on_ok ? need : need - 1; return TRUE;
}
static BOOL name_a(const char *v, char *buf, DWORD *size, int count_nul_on_ok) {
    if (!size) { K32_ERR(ERROR_INVALID_PARAMETER); return FALSE; }
    DWORD need = (DWORD)strlen(v) + 1;
    if (!buf || *size < need) { *size = need; K32_ERR(count_nul_on_ok ? ERROR_INSUFFICIENT_BUFFER : 111); return FALSE; }
    memcpy(buf, v, need); *size = count_nul_on_ok ? need : need - 1; return TRUE;
}
/* GetComputerName returns the length without NUL; GetUserName with it. */
BOOL w64_GetComputerNameW(WCHAR *b, DWORD *n) { return name_w("ANDROID", b, n, 0); }
BOOL w64_GetComputerNameA(char *b, DWORD *n) { return name_a("ANDROID", b, n, 0); }
BOOL w64_GetComputerNameExW(DWORD fmt, WCHAR *b, DWORD *n) { (void)fmt; return name_w("ANDROID", b, n, 0); }
BOOL w64_GetUserNameW(WCHAR *b, DWORD *n) { return name_w("Player", b, n, 1); }
BOOL w64_GetUserNameA(char *b, DWORD *n) { return name_a("Player", b, n, 1); }

/* ---------------------------------------------------------------- startup info */
typedef struct { DWORD cb; uint64_t lpReserved, lpDesktop, lpTitle; DWORD dwX, dwY, dwXSize, dwYSize, dwXCountChars, dwYCountChars,
                 dwFillAttribute, dwFlags; uint16_t wShowWindow, cbReserved2; uint64_t lpReserved2; HANDLE hStdInput, hStdOutput, hStdError; } STARTUPINFOW;
extern HANDLE w64_GetStdHandle(DWORD);
void w64_GetStartupInfoW(STARTUPINFOW *si) {
    if (!si) return;
    memset(si, 0, sizeof *si); si->cb = sizeof *si; si->wShowWindow = 1 /* SW_SHOWNORMAL */;
    si->hStdInput = w64_GetStdHandle((DWORD)-10); si->hStdOutput = w64_GetStdHandle((DWORD)-11); si->hStdError = w64_GetStdHandle((DWORD)-12);
}
void w64_GetStartupInfoA(STARTUPINFOW *si) { w64_GetStartupInfoW(si); }   /* same layout */

/* ------------------------------------------------- unhandled exception filter */
static _Atomic uint64_t g_filter;
uint64_t k32_unhandled_filter(void) { return g_filter; }
uint64_t w64_SetUnhandledExceptionFilter(uint64_t f) { return atomic_exchange(&g_filter, f); }
/* Called with EXCEPTION_POINTERS*: run the game's filter (it writes its crash
 * log) and report EXCEPTION_EXECUTE_HANDLER so the caller terminates. */
LONG w64_UnhandledExceptionFilter(void *ep) {
    uint64_t f = g_filter;
    w64_log("UnhandledExceptionFilter (game filter %#llx)", (unsigned long long)f);
    if (f) return (LONG)k32_call(f, 1, (uint64_t)(uintptr_t)ep, 0, 0, 0);
    return 1;
}

/* ---------------------------------------------------------------- misc */
static DWORD g_errmode;
UINT w64_SetErrorMode(UINT m) { UINT o = g_errmode; g_errmode = m; return o; }
UINT w64_GetErrorMode(void) { return g_errmode; }
BOOL w64_SetThreadErrorMode(DWORD m, DWORD *old) { if (old) *old = g_errmode; g_errmode = m; return TRUE; }
BOOL w64_IsDebuggerPresent(void) { return FALSE; }
BOOL w64_CheckRemoteDebuggerPresent(HANDLE h, BOOL *p) { (void)h; if (p) *p = FALSE; return TRUE; }
DWORD w64_SetThreadExecutionState(DWORD f) { static DWORD s = 0x80000000u; DWORD o = s; if (f & 0x80000000u) s = f; return o; }
void w64_FlushProcessWriteBuffers(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
size_t w64_GetLargePageMinimum(void) { return 0; }
UINT w64_GetSystemFirmwareTable(DWORD sig, DWORD id, void *buf, DWORD n) { (void)sig; (void)id; (void)buf; (void)n; K32_ERR(1 /* ERROR_INVALID_FUNCTION */); return 0; }
BOOL w64_SetProcessWorkingSetSize(HANDLE h, size_t mn, size_t mx) { (void)h; w64_log("SetProcessWorkingSetSize %zu..%zu MB (ignored)", mn >> 20, mx >> 20); return TRUE; }
BOOL w64_SetProcessWorkingSetSizeEx(HANDLE h, size_t mn, size_t mx, DWORD f) { (void)f; return w64_SetProcessWorkingSetSize(h, mn, mx); }
DWORD w64_SetThreadIdealProcessor(HANDLE h, DWORD p) { (void)h; (void)p; return 0; }
BOOL w64_SetThreadIdealProcessorEx(HANDLE h, void *p, void *old) { (void)h; (void)p; if (old) memset(old, 0, 4); return TRUE; }
DWORD w64_SetCriticalSectionSpinCount(void *cs, DWORD n) { (void)cs; (void)n; return 0; }
BOOL w64_SetHandleInformation(HANDLE h, DWORD m, DWORD f) { (void)h; (void)m; (void)f; return TRUE; }
BOOL w64_GetHandleInformation(HANDLE h, DWORD *f) { (void)h; if (f) *f = 0; return TRUE; }
BOOL w64_CancelIo(HANDLE h) { (void)h; return TRUE; }
BOOL w64_CancelIoEx(HANDLE h, void *ov) { (void)h; (void)ov; return TRUE; }
BOOL w64_SetConsoleTitleA(LPCSTR t) { (void)t; return TRUE; }
BOOL w64_SetConsoleTitleW(LPCWSTR t) { (void)t; return TRUE; }
BOOL w64_FreeConsole(void) { return TRUE; }
BOOL w64_SetPriorityClass(HANDLE h, DWORD c) { (void)h; (void)c; return TRUE; }
DWORD w64_GetPriorityClass(HANDLE h) { (void)h; return 0x20; /* NORMAL_PRIORITY_CLASS */ }
BOOL w64_SetProcessPriorityBoost(HANDLE h, BOOL d) { (void)h; (void)d; return TRUE; }
BOOL w64_SetThreadPriorityBoost(HANDLE h, BOOL d) { (void)h; (void)d; return TRUE; }
LONG w64_SetThreadDescription(HANDLE h, LPCWSTR d) { (void)h; (void)d; return 0; }
BOOL w64_SetProcessDPIAware(void) { return TRUE; }

/* STUB-FAIL: the feature is off in this port (IMPORTS.md gives the reasons). */
#define FAIL_BOOL(name, err, ...) BOOL w64_##name(__VA_ARGS__) { K32_ERR(err); return FALSE; }
#define ERROR_NOT_SUPPORTED 50u
#define ERROR_PRIVILEGE_NOT_HELD 1314u
FAIL_BOOL(CreateSymbolicLinkW, ERROR_PRIVILEGE_NOT_HELD, LPCWSTR a, LPCWSTR b, DWORD f)
FAIL_BOOL(PeekNamedPipe, ERROR_BROKEN_PIPE, HANDLE h, void *b, DWORD n, DWORD *r, DWORD *a, DWORD *l)
FAIL_BOOL(TerminateThread, ERROR_ACCESS_DENIED, HANDLE h, DWORD c)
FAIL_BOOL(ReadDirectoryChangesW, ERROR_NOT_SUPPORTED, HANDLE h, void *b, DWORD n, BOOL s, DWORD f, DWORD *r, void *ov, uint64_t cr)
FAIL_BOOL(CreateProcessW, ERROR_ACCESS_DENIED, LPCWSTR a, WCHAR *c, void *pa, void *ta, BOOL i, DWORD f, void *e, LPCWSTR d, void *si, void *pi)
FAIL_BOOL(AllocConsole, ERROR_ACCESS_DENIED, void)
FAIL_BOOL(AttachConsole, ERROR_INVALID_HANDLE, DWORD p)
FAIL_BOOL(GetConsoleScreenBufferInfo, ERROR_INVALID_HANDLE, HANDLE h, void *i)
FAIL_BOOL(GetConsoleScreenBufferInfoEx, ERROR_INVALID_HANDLE, HANDLE h, void *i)
FAIL_BOOL(SetConsoleScreenBufferInfoEx, ERROR_INVALID_HANDLE, HANDLE h, void *i)
FAIL_BOOL(SetConsoleWindowInfo, ERROR_INVALID_HANDLE, HANDLE h, BOOL a, void *r)
FAIL_BOOL(SetCurrentConsoleFontEx, ERROR_INVALID_HANDLE, HANDLE h, BOOL m, void *f)
FAIL_BOOL(SetConsoleTextAttribute, ERROR_INVALID_HANDLE, HANDLE h, uint16_t a)
FAIL_BOOL(DeviceIoControl, ERROR_NOT_SUPPORTED, HANDLE h, DWORD code, void *in, DWORD ni, void *out, DWORD no, DWORD *r, void *ov)
FAIL_BOOL(LookupPrivilegeValueW, ERROR_NOT_SUPPORTED, LPCWSTR s, LPCWSTR n, void *l)
FAIL_BOOL(AdjustTokenPrivileges, ERROR_NOT_SUPPORTED, HANDLE t, BOOL d, void *n, DWORD l, void *p, DWORD *r)
FAIL_BOOL(OpenProcessToken, ERROR_ACCESS_DENIED, HANDLE p, DWORD a, HANDLE *t)
FAIL_BOOL(ShellExecuteExW, ERROR_ACCESS_DENIED, void *info)
BOOL w64_SetConsoleScreenBufferSize(HANDLE h, uint32_t c) { (void)h; (void)c; K32_ERR(ERROR_INVALID_HANDLE); return FALSE; }
HANDLE w64_OpenMutexW(DWORD a, BOOL i, LPCWSTR n) { (void)a; (void)i; (void)n; K32_ERR(ERROR_FILE_NOT_FOUND); return NULL; }   /* no other instance */
HANDLE w64_OpenProcess(DWORD a, BOOL i, DWORD pid) { (void)a; (void)i; (void)pid; K32_ERR(ERROR_ACCESS_DENIED); return NULL; }
DWORD w64_SuspendThread(HANDLE h) { (void)h; K32_ERR(ERROR_ACCESS_DENIED); return (DWORD)-1; }
HANDLE w64_GetConsoleWindow(void) { return NULL; }
uint64_t w64_ShellExecuteW(HANDLE w, LPCWSTR op, LPCWSTR f, LPCWSTR p, LPCWSTR d, int s) {
    (void)w; (void)op; (void)p; (void)d; (void)s; char u[1024] = ""; if (f) k32_w_to_utf8(f, u, sizeof u);
    w64_log("ShellExecuteW refused: %s", u); return 2;            /* <= 32: failure */
}
/* ETW: off */
DWORD w64_EventRegister(const void *guid, uint64_t cb, void *ctx, uint64_t *h) { (void)guid; (void)cb; (void)ctx; if (h) *h = 0; return 0; }
DWORD w64_EventUnregister(uint64_t h) { (void)h; return 0; }
DWORD w64_EventWriteTransfer(uint64_t h, const void *d, const void *a, const void *r, DWORD n, void *data) { (void)h; (void)d; (void)a; (void)r; (void)n; (void)data; return 0; }
DWORD w64_EventWrite(uint64_t h, const void *d, DWORD n, void *data) { (void)h; (void)d; (void)n; (void)data; return 0; }
DWORD w64_EventSetInformation(uint64_t h, DWORD c, void *i, DWORD n) { (void)h; (void)c; (void)i; (void)n; return 0; }

/* ---------------------------------------------------------------- init */
extern void k32_env_init(void), k32_cmdline_init(const char *);
void k32_sys_init(void) {
    cpu_scan();
    k32_env_init();
    k32_cmdline_init(getenv("SM_EXTRA_ARGS"));    /* extra game arguments for testing, appended after -nolauncher */
    if (g_freq_known) {
        char b[256]; size_t k = 0;
        for (DWORD i = 0; i < g_ncpu && k + 16 < sizeof b; i++) k += (size_t)snprintf(b + k, sizeof b - k, "%s%u", i ? " " : "", g_maxfreq[i] / 1000);
        w64_log("k32: CPU max MHz: %s", b);
    }
}

/* Not a packaged (Store) app: the package queries all answer APPMODEL_ERROR_NO_PACKAGE. */
#define APPMODEL_ERROR_NO_PACKAGE 15700
LONG w64_GetCurrentPackageId(uint32_t *len, uint8_t *buf) { (void)buf; if (len) *len = 0; return APPMODEL_ERROR_NO_PACKAGE; }
LONG w64_GetCurrentPackageFullName(uint32_t *len, WCHAR *name) { (void)name; if (len) *len = 0; return APPMODEL_ERROR_NO_PACKAGE; }
LONG w64_GetCurrentPackageFamilyName(uint32_t *len, WCHAR *name) { (void)name; if (len) *len = 0; return APPMODEL_ERROR_NO_PACKAGE; }

const W64Shim w64_k32_sys_shims[] = {
#define K(n) W64_SHIM("KERNEL32.dll", n),
    K(GetCurrentProcessorNumber) K(GetCurrentProcessorNumberEx) K(GetActiveProcessorCount) K(GetMaximumProcessorCount)
    K(GetActiveProcessorGroupCount) K(GetLogicalProcessorInformation) K(GetLogicalProcessorInformationEx) K(IsProcessorFeaturePresent)
    K(GlobalMemoryStatusEx) K(GlobalMemoryStatus) K(GetPhysicallyInstalledSystemMemory) K(K32GetProcessMemoryInfo)
    K(GetVersionExW) K(GetVersionExA) K(GetVersion) K(VerSetConditionMask) K(VerifyVersionInfoW)
    K(GetCurrentPackageId) K(GetCurrentPackageFullName) K(GetCurrentPackageFamilyName)
    K(GetComputerNameW) K(GetComputerNameA) K(GetComputerNameExW) K(GetStartupInfoW) K(GetStartupInfoA)
    K(SetUnhandledExceptionFilter) K(UnhandledExceptionFilter)
    K(SetErrorMode) K(GetErrorMode) K(SetThreadErrorMode) K(IsDebuggerPresent) K(CheckRemoteDebuggerPresent)
    K(SetThreadExecutionState) K(FlushProcessWriteBuffers) K(GetLargePageMinimum) K(GetSystemFirmwareTable)
    K(SetProcessWorkingSetSize) K(SetProcessWorkingSetSizeEx) K(SetThreadIdealProcessor) K(SetThreadIdealProcessorEx)
    K(SetCriticalSectionSpinCount) K(SetHandleInformation) K(GetHandleInformation) K(CancelIo) K(CancelIoEx)
    K(SetConsoleTitleA) K(SetConsoleTitleW) K(FreeConsole) K(SetPriorityClass) K(GetPriorityClass)
    K(SetProcessPriorityBoost) K(SetThreadPriorityBoost) K(SetThreadDescription)
    K(CreateSymbolicLinkW) K(PeekNamedPipe) K(TerminateThread) K(ReadDirectoryChangesW) K(CreateProcessW)
    K(AllocConsole) K(AttachConsole) K(GetConsoleScreenBufferInfo) K(GetConsoleScreenBufferInfoEx) K(SetConsoleScreenBufferInfoEx)
    K(SetConsoleWindowInfo) K(SetCurrentConsoleFontEx) K(SetConsoleTextAttribute) K(SetConsoleScreenBufferSize)
    K(DeviceIoControl) K(OpenMutexW) K(OpenProcess) K(SuspendThread) K(GetConsoleWindow)
#undef K
    { "PSAPI.DLL", "GetProcessMemoryInfo", (W64Fn)w64_K32GetProcessMemoryInfo },
    W64_SHIM("ntdll.dll", RtlGetVersion), W64_SHIM("ntdll.dll", RtlGetNtVersionNumbers), W64_SHIM("ntdll.dll", RtlVerifyVersionInfo),
    { "ntdll.dll", "VerSetConditionMask", (W64Fn)w64_VerSetConditionMask },
    W64_SHIM("version.dll", GetFileVersionInfoSizeW), W64_SHIM("version.dll", GetFileVersionInfoSizeA),
    W64_SHIM("version.dll", GetFileVersionInfoW), W64_SHIM("version.dll", GetFileVersionInfoA),
    W64_SHIM("version.dll", GetFileVersionInfoExW), W64_SHIM("version.dll", GetFileVersionInfoSizeExW),
    W64_SHIM("version.dll", VerQueryValueW), W64_SHIM("version.dll", VerQueryValueA),
    W64_SHIM("ADVAPI32.dll", GetUserNameW), W64_SHIM("ADVAPI32.dll", GetUserNameA),
    W64_SHIM("ADVAPI32.dll", LookupPrivilegeValueW), W64_SHIM("ADVAPI32.dll", AdjustTokenPrivileges), W64_SHIM("ADVAPI32.dll", OpenProcessToken),
    W64_SHIM("ADVAPI32.dll", EventRegister), W64_SHIM("ADVAPI32.dll", EventUnregister), W64_SHIM("ADVAPI32.dll", EventWriteTransfer),
    W64_SHIM("ADVAPI32.dll", EventWrite), W64_SHIM("ADVAPI32.dll", EventSetInformation),
    W64_SHIM("SHELL32.dll", ShellExecuteW), W64_SHIM("SHELL32.dll", ShellExecuteExW),
    W64_SHIM("USER32.dll", SetProcessDPIAware),
    { NULL, NULL, NULL }
};

/* ---------------------------------------------------------- registration */
typedef void (*reg_fn)(const W64Shim *, int);
extern void rt64_register_shims(const W64Shim *table, int prio) __attribute__((weak));
static void __attribute__((constructor)) k32_register(void) {
    if (!rt64_register_shims) return;          /* host tests without the core */
    const W64Shim *const T[] = { w64_k32_sync_shims, w64_k32_thread_shims, w64_k32_file_shims,
                                 w64_k32_time_shims, w64_k32_str_shims, w64_k32_sys_shims };
    for (unsigned i = 0; i < sizeof T / sizeof *T; i++) rt64_register_shims(T[i], 20 /* RT64_PRIO_REAL */);
}
