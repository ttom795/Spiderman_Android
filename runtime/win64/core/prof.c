/* Sampling profiler (rt64_prof_start; not started in this version).
 *
 * Every game thread (the start-up thread, CreateThread threads and thread-pool workers) gets its own
 * CPU-time timer that sends SIGPROF to that thread after every 2 ms of its CPU time. (0.1.41 used one
 * process timer: Linux delivered nearly all of those signals to Android's main UI thread, which was
 * asleep in libc, so the profile showed "SDLActivity 100%, libc 98%" and nothing of the game.)
 * The handler only stores the interrupted host pc and the thread id in a ring. Every 20 s a reporter
 * thread turns them into a few log.txt lines:
 *   - where the time went by module: the game's recompiled code, the rest of libmain (runtime,
 *     shims), vkd3d-proton, the Vulkan driver, libc and others;
 *   - the busiest threads (by name);
 *   - the top recompiled game functions (guest address), and the top runtime functions by symbol.
 * Game functions are found by host address in a copy of rt64_funcs sorted by host pointer. */
#define _GNU_SOURCE
#include "core_int.h"
#include <dlfcn.h>
#include <link.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <fcntl.h>
#include <sys/mman.h>

#define RING (1u << 18)
static uintptr_t g_pc[RING];
static uint64_t g_caller[RING];               /* for samples outside game code: the game function behind them */
static int32_t g_tid[RING];
static _Atomic uint32_t g_head;
static uint32_t g_tail;
static uint64_t guest_of(uintptr_t pc);
/* stack range of each profiled thread, so the frame walk never reads outside a stack */
typedef struct { _Atomic int32_t tid; uintptr_t lo, hi; } Stk;
static Stk g_stk[256];
static int stack_of(int32_t tid, uintptr_t *lo, uintptr_t *hi) {
    for (int k = 0; k < 256; k++) if (atomic_load_explicit(&g_stk[k].tid, memory_order_acquire) == tid) { *lo = g_stk[k].lo; *hi = g_stk[k].hi; return 1; }
    return 0;
}

/* 0.1.135, profiler only: return addresses on the interrupted thread's guest stack (the game functions it is
 * inside of, not only the one running), counted lock-free from the signal handler; code_dump folds them into the
 * list of game code that runs. */
typedef struct { _Atomic uint64_t key; _Atomic uint32_t n; } RetE;
enum { RETS_N = 1 << 18 };
static RetE *g_rets;
static void rets_add(uint64_t v) {
    size_t i = (size_t)(v * 0x9E3779B97F4A7C15ull >> 40) & (RETS_N - 1);
    for (int k = 0; k < 64; k++, i = (i + 1) & (RETS_N - 1)) {
        uint64_t cur = atomic_load_explicit(&g_rets[i].key, memory_order_relaxed);
        if (!cur && atomic_compare_exchange_strong(&g_rets[i].key, &cur, v)) cur = v;
        if (cur == v) { atomic_fetch_add_explicit(&g_rets[i].n, 1, memory_order_relaxed); return; }
    }
}
static void guest_stack_sample(void) {
    RtThread *t = rt64_thread_current();
    if (!t) return;
    uint64_t sp = t->cpu.r[4], slo = (uint64_t)(uintptr_t)t->stack_lo, hi = (uint64_t)(uintptr_t)t->stack_hi;
    uint64_t lo = rt64_image.base + 0x1000, end = rt64_image.base + rt64_image.size;
    if (sp < slo || sp >= hi) return;
    int n = 0;
    for (uint64_t p = sp & ~7ull; p + 8 <= hi && p < sp + 4096 && n < 16; p += 8) {
        uint64_t v = *(const uint64_t *)(uintptr_t)p;
        if (v < lo + 6 || v >= end) continue;
        const uint8_t *c = (const uint8_t *)(uintptr_t)v;
        if (c[-5] != 0xE8 && !(c[-6] == 0xFF && c[-5] == 0x15) && !(c[-2] == 0xFF && (c[-1] & 0xF8) == 0xD0)
            && !(c[-3] == 0xFF && (c[-2] & 0x38) == 0x10)) continue;      /* not after a call */
        rets_add(v); n++;
    }
}
static void on_prof(int sig, siginfo_t *si, void *uc_) {
    (void)sig; (void)si;
    ucontext_t *uc = uc_;
    uint64_t caller = 0;
#if defined(__aarch64__)
    uintptr_t pc = (uintptr_t)uc->uc_mcontext.pc;
    if (!guest_of(pc)) {
        /* walk the frame-pointer chain (x29) a few frames up to the first recompiled game function */
        uintptr_t sp = (uintptr_t)uc->uc_mcontext.sp, fp = (uintptr_t)uc->uc_mcontext.regs[29], slo = 0, shi = 0;
        caller = guest_of((uintptr_t)uc->uc_mcontext.regs[30]);
        int have = stack_of((int32_t)syscall(SYS_gettid), &slo, &shi);
        for (int d = 0; have && !caller && d < 16; d++) {
            if (fp < sp || fp < slo || shi < 16 || fp > shi - 16 || (fp & 7)) break;   /* 0.1.111: fp + 16 wrapped to 0 for fp ~0xfff..f0 (SIGSEGV in log f8e7da98) */
            uintptr_t *fr = (uintptr_t *)fp;
            caller = guest_of(fr[1]);
            if (fr[0] <= fp) break;
            fp = fr[0];
        }
    }
#elif defined(__x86_64__)
    uintptr_t pc = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
#else
    uintptr_t pc = 0;
#endif
    if (g_rets) guest_stack_sample();
    uint32_t i = atomic_fetch_add_explicit(&g_head, 1, memory_order_relaxed);
    g_pc[i & (RING - 1)] = pc;
    g_caller[i & (RING - 1)] = caller;
    g_tid[i & (RING - 1)] = (int32_t)syscall(SYS_gettid);
}

typedef struct { uintptr_t host; uint64_t va; } ByHost;
static ByHost *g_by; static size_t g_nby;
static uintptr_t g_lo, g_hi;                  /* host range of the recompiled game code */
static int cmp_host(const void *a, const void *b) {
    uintptr_t x = ((const ByHost *)a)->host, y = ((const ByHost *)b)->host;
    return x < y ? -1 : x > y;
}
static uint64_t guest_of(uintptr_t pc) {
    if (!g_nby || pc < g_lo || pc >= g_hi) return 0;
    size_t lo = 0, hi = g_nby;
    while (lo + 1 < hi) { size_t m = (lo + hi) / 2; if (g_by[m].host <= pc) lo = m; else hi = m; }
    return g_by[lo].host <= pc && pc - g_by[lo].host < (1u << 20) ? g_by[lo].va : 0;
}

/* small open-addressing counters */
typedef struct { uint64_t key; uint32_t n; } Cnt;
static void cnt_add(Cnt *t, size_t cap, uint64_t key) {
    size_t i = (size_t)(key * 0x9E3779B97F4A7C15ull >> 40) & (cap - 1);
    for (size_t k = 0; k < cap; k++, i = (i + 1) & (cap - 1)) {
        if (t[i].key == key) { t[i].n++; return; }
        if (!t[i].key) { t[i].key = key; t[i].n = 1; return; }
    }
}
static void cnt_addn(Cnt *t, size_t cap, uint64_t key, uint32_t n) {
    size_t i = (size_t)(key * 0x9E3779B97F4A7C15ull >> 40) & (cap - 1);
    for (size_t k = 0; k < cap; k++, i = (i + 1) & (cap - 1)) {
        if (t[i].key == key) { t[i].n += n; return; }
        if (!t[i].key) { t[i].key = key; t[i].n = n; return; }
    }
}
static int cmp_cnt(const void *a, const void *b) { return (int)((const Cnt *)b)->n - (int)((const Cnt *)a)->n; }

static const char *base_name(const char *p) { const char *s = p ? strrchr(p, '/') : NULL; return s ? s + 1 : (p ? p : "?"); }

/* executable segments of every loaded library (dl_iterate_phdr: cheap; dladdr scans symbol tables) */
typedef struct { uintptr_t lo, hi; char name[48]; uint32_t n; } Mod;
static Mod g_mod[96]; static int g_nmod;
static int phdr_cb(struct dl_phdr_info *info, size_t sz, void *arg) {
    (void)sz; (void)arg;
    for (int i = 0; i < info->dlpi_phnum && g_nmod < 96; i++) {
        const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
        if (ph->p_type != PT_LOAD || !(ph->p_flags & PF_X)) continue;
        Mod *m = &g_mod[g_nmod++];
        m->lo = info->dlpi_addr + ph->p_vaddr; m->hi = m->lo + ph->p_memsz;
        snprintf(m->name, sizeof m->name, "%s", base_name(info->dlpi_name && *info->dlpi_name ? info->dlpi_name : "main"));
    }
    return 0;
}
static Mod *mod_of(uintptr_t pc) {
    for (int i = 0; i < g_nmod; i++) if (pc >= g_mod[i].lo && pc < g_mod[i].hi) return &g_mod[i];
    return NULL;
}

/* code outside every library the linker lists (the custom Vulkan driver is loaded into its own
   namespace) and our own stripped libmain.so: name it from /proc/self/maps as file+offset, 64 KB granular
   so nearby code merges (256 bytes for libmain.so) */
static void map_name(uintptr_t a, char *out, size_t n) {
    snprintf(out, n, "unknown");
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        unsigned long lo, hi, off; char perm[8]; char path[400] = "";
        if (sscanf(line, "%lx-%lx %7s %lx %*s %*s %399[^\n]", &lo, &hi, perm, &off, path) < 4) continue;
        if (a < lo || a >= hi) continue;
        const char *p = path; while (*p == ' ') p++;
        /* our own libmain.so is stripped: 256-byte steps, resolved against the unstripped build */
        unsigned long gran = strstr(p, "libmain.so") ? ~0xFFul : ~0xFFFFul;
        if (*p) snprintf(out, n, "%s+%#lx", base_name(p), (unsigned long)((a - lo + off) & gran));
        else snprintf(out, n, "anon(%s)", perm);
        break;
    }
    fclose(f);
}
/* 0.1.135: which code the game really runs, so a later build can lay that code out together (TJ's 0.1.134 runs
 * wait on storage: 12-15k pages a second read back; in 0.1.65 the main thread waited on its own code pages, and the
 * recompiled game is ~234 MB of code with the hot functions spread all through it).
 *   - always: every 20 s one line with how much of libmain's code is in memory and how many code pages came back
 *     into memory since the last line (rt64_code_report, from the memory watcher);
 *   - with the profiler on: read-ahead is turned off for that code (MADV_RANDOM, so a page in memory is a page that
 *     ran, not a neighbour read with it), its pages cached by earlier runs are dropped first (POSIX_FADV_DONTNEED;
 *     pages this process already uses stay), every 20 s the pages in memory are added to a bitmap, and every sampled
 *     game function is counted. At 3, 6 and 10 minutes the log gets the bitmap and the sampled functions (most
 *     first) as base64, ~1 KB a line; tools/lift64/code_order.py turns them into a link order. */
static uintptr_t g_tx_lo, g_tx_hi, g_tx_base; static size_t g_tx_np, g_tx_pg; static char g_tx_path[512];
static uint8_t *g_tx_vec, *g_tx_prev, *g_tx_bits;
static pthread_mutex_t g_tx_mu = PTHREAD_MUTEX_INITIALIZER;
enum { CUM_N = 1 << 18 };
static Cnt *g_cum;
static int tx_phdr(struct dl_phdr_info *info, size_t sz, void *arg) {
    (void)sz;
    uintptr_t self = (uintptr_t)arg;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
        if (ph->p_type != PT_LOAD || !(ph->p_flags & PF_X)) continue;
        uintptr_t lo = info->dlpi_addr + ph->p_vaddr, hi = lo + ph->p_memsz;
        if (self < lo || self >= hi) continue;
        long pg = sysconf(_SC_PAGESIZE); if (pg <= 0) pg = 4096;
        g_tx_pg = (size_t)pg;
        g_tx_lo = lo & ~(uintptr_t)(pg - 1); g_tx_hi = (hi + pg - 1) & ~(uintptr_t)(pg - 1); g_tx_base = info->dlpi_addr;
        snprintf(g_tx_path, sizeof g_tx_path, "%s", info->dlpi_name ? info->dlpi_name : "");
        return 1;
    }
    return 0;
}
static int tx_init(void) {
    if (g_tx_np) return 1;
    dl_iterate_phdr(tx_phdr, (void *)(uintptr_t)&tx_phdr);
    if (g_tx_hi <= g_tx_lo) return 0;
    size_t np = (g_tx_hi - g_tx_lo) / g_tx_pg;
    g_tx_vec = calloc(np, 1); g_tx_prev = calloc(np, 1); g_tx_bits = calloc((np + 7) / 8, 1);
    if (!g_tx_vec || !g_tx_prev || !g_tx_bits) return 0;
    g_tx_np = np;
    return 1;
}
/* pages in memory now (and, with the profiler, added to the bitmap); *back = pages in memory now that were not last time */
static size_t tx_scan(size_t *back) {
    size_t in = 0, nb = 0;
    if (mincore((void *)g_tx_lo, g_tx_hi - g_tx_lo, (unsigned char *)g_tx_vec)) { *back = 0; return 0; }
    for (size_t i = 0; i < g_tx_np; i++) {
        int r = g_tx_vec[i] & 1;
        in += (size_t)r; nb += (size_t)(r && !g_tx_prev[i]);
        g_tx_prev[i] = (uint8_t)r;
        if (r) g_tx_bits[i >> 3] |= (uint8_t)(1u << (i & 7));
    }
    *back = nb;
    return in;
}
/* pages of [lo, hi) mapped in this process's page tables (/proc/self/pagemap bit 63): code that ran, or that the
 * kernel mapped next to it (fault-around) */
static size_t tx_mapped(void) {
    int fd = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC); if (fd < 0) return (size_t)-1;
    static uint64_t buf[4096]; size_t n = 0;
    for (size_t i = 0; i < g_tx_np; ) {
        size_t k = g_tx_np - i < 4096 ? g_tx_np - i : 4096;
        ssize_t r = pread(fd, buf, k * 8, (off_t)(((g_tx_lo / g_tx_pg) + i) * 8));
        if (r <= 0) { n = (size_t)-1; break; }
        for (size_t j = 0; j < (size_t)r / 8; j++) n += (size_t)(buf[j] >> 63);
        i += (size_t)r / 8;
    }
    close(fd);
    return n;
}
/* 0.1.136: the profiler run of 0.1.135 (TJ, log 86a6363b) had all 223 MB of libmain's code in memory for the whole
 * run while the game's data was read back from storage at 10-17k pages a second: the code file's pages come into the
 * cache when the APK is installed (the library is extracted), and the game runs a small part of it (10,886 functions
 * sampled of 493k). Every 20 s the code file's cached pages that no page table maps are dropped
 * (POSIX_FADV_DONTNEED; the code in use is mapped and stays; dirty pages right after an install are skipped until
 * they are written). RT64_CODE_DROP=0 leaves the cache alone. */
/* 0.1.137: off by default. The premise was wrong: on Android mincore() reports every page of a file the app does not
 * own (libmain.so) as in memory, so "all 223 MB in memory" was never measured, and dropping the cached pages no page
 * table maps also throws away the code the kernel had read ahead around each code fault. RT64_CODE_DROP=1 turns it on. */
static int code_drop_on(void) { static int v = -1; if (v < 0) { const char *e = getenv("RT64_CODE_DROP"); v = e && *e == '1'; } return v; }
void rt64_code_drop_now(void) {                         /* once at start-up, before the game's code runs */
    if (!code_drop_on()) return;
    pthread_mutex_lock(&g_tx_mu);
    if (tx_init() && g_tx_path[0]) {
        int fd = open(g_tx_path, O_RDONLY | O_CLOEXEC);
        if (fd >= 0) { posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED); close(fd); }
        size_t b0, in = tx_scan(&b0);
        rt64_log("code: %.0f of libmain's %.0f MB of code in memory at start-up after dropping the unused (pages still waiting to be written after an install stay until a later pass)",
                 (double)in * g_tx_pg / 1048576.0, (double)g_tx_np * g_tx_pg / 1048576.0);
    }
    pthread_mutex_unlock(&g_tx_mu);
}
/* 0.1.137: the game code that runs most, packed together at the start of libmain's code by the link order
 * (tools/lift64/libmain_order.txt, made by tools/lift64/code_order.py from TJ's 0.1.135 profiler run: 10,886
 * functions, 20.8 MB, that were spread over 38.5 MB of pages across 189 MB of game code). The order file starts
 * and ends with these two markers. Every 4 s the packed range is asked for again (MADV_WILLNEED): pages Android
 * dropped come back in one large read instead of one storage wait per page on the main thread; pages still in
 * memory cost nothing. The bytes that took are counted (/proc/thread-self/io read_bytes). RT64_HOT_CODE=0 off. */
__attribute__((noinline, used)) int rt64_hot_code_begin(void) { return 1; }
__attribute__((noinline, used)) int rt64_hot_code_end(void) { return 2; }
static unsigned long long thread_read_bytes(void) {
    char b[512]; int fd = open("/proc/thread-self/io", O_RDONLY | O_CLOEXEC); if (fd < 0) return 0;
    ssize_t n = read(fd, b, sizeof b - 1); close(fd); if (n <= 0) return 0; b[n] = 0;
    char *p = strstr(b, "\nread_bytes:"); return p ? strtoull(p + 12, NULL, 10) : 0;
}
static uintptr_t g_hot_lo, g_hot_hi; static unsigned long long g_hot_read; static int g_hot_state;
void rt64_hot_code_keep(void) {
    if (!g_hot_state) {
        uintptr_t a = (uintptr_t)&rt64_hot_code_begin, b = (uintptr_t)&rt64_hot_code_end;
        const char *e = getenv("RT64_HOT_CODE");
        g_hot_lo = a & ~(uintptr_t)4095; g_hot_hi = (b + 4095) & ~(uintptr_t)4095;
        Dl_info di; uintptr_t lib = dladdr((void *)a, &di) ? (uintptr_t)di.dli_fbase : 0;
        if (e && *e == '0') g_hot_state = -1;
        else if (b <= a || b - a < (1u << 20) || b - a > (96u << 20)) {
            g_hot_state = -1; rt64_log("code: game code not packed (built without tools/lift64/libmain_order.txt)");
        } else {
            g_hot_state = 1;
            rt64_log("code: the game code that ran most in the profiler run is packed in %.1f MB at libmain+%#lx; read back in when Android drops it (checked every 4 s)",
                     (double)(g_hot_hi - g_hot_lo) / 1048576.0, (unsigned long)(g_hot_lo - lib));
        }
    }
    if (g_hot_state <= 0) return;
    static struct timespec last; struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    if (last.tv_sec && (t.tv_sec - last.tv_sec) * 1000 + (t.tv_nsec - last.tv_nsec) / 1000000 < 4000) return;
    last = t;
    unsigned long long r0 = thread_read_bytes();
    madvise((void *)g_hot_lo, g_hot_hi - g_hot_lo, MADV_WILLNEED);
    unsigned long long r1 = thread_read_bytes();
    if (r1 > r0) g_hot_read += r1 - r0;
}
void rt64_code_report(double secs) {
    if (g_hot_state > 0) {
        static unsigned long long r0;
        rt64_log("code: %.1f MB of the packed game code had to be read back in %.0f s", (double)(g_hot_read - r0) / 1048576.0, secs);
        r0 = g_hot_read;
    }
    if (!code_drop_on()) return;                        /* 0.1.137: the mincore figures below mean nothing on Android */
    pthread_mutex_lock(&g_tx_mu);
    static int first = 1;
    if (tx_init()) {
        size_t back = 0, in = tx_scan(&back), mapped = tx_mapped();
        double mb = (double)g_tx_pg / 1048576.0;
        size_t after = in;
        if (code_drop_on() && g_tx_path[0]) {
            int fd = open(g_tx_path, O_RDONLY | O_CLOEXEC);
            if (fd >= 0) { posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED); close(fd); size_t b2; after = tx_scan(&b2); }
        }
        if (!first)
            rt64_log("code: %.0f of libmain's %.0f MB of code in memory (%.0f MB of it mapped), %.0f MB after dropping the unused; %zu code pages (%.1f MB) came back into memory in %.0f s",
                     in * mb, g_tx_np * mb, mapped == (size_t)-1 ? -1.0 : mapped * mb, after * mb, back, back * mb, secs);
        first = 0;
    }
    pthread_mutex_unlock(&g_tx_mu);
}
static const char g_b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static void b64_lines(const char *what, const uint8_t *p, size_t n) {
    enum { LB = 720 };                                   /* bytes per line: 960 characters */
    static char out[LB / 3 * 4 + 8];
    size_t parts = (n + LB - 1) / LB;
    for (size_t k = 0; k < parts; k++) {
        size_t a = k * LB, e = a + LB < n ? a + LB : n, o = 0;
        for (size_t i = a; i < e; i += 3) {
            uint32_t v = (uint32_t)p[i] << 16 | (i + 1 < e ? (uint32_t)p[i + 1] << 8 : 0u) | (i + 2 < e ? (uint32_t)p[i + 2] : 0u);
            out[o++] = g_b64[v >> 18 & 63]; out[o++] = g_b64[v >> 12 & 63];
            out[o++] = i + 1 < e ? g_b64[v >> 6 & 63] : '='; out[o++] = i + 2 < e ? g_b64[v & 63] : '=';
        }
        out[o] = 0;
        rt64_log("profile: %s %zu/%zu: %s", what, k + 1, parts, out);
    }
}
static uint64_t *g_va_sorted; static size_t g_nva;
static int cmp_u64(const void *a, const void *b) { uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b; return x < y ? -1 : x > y; }
static uint64_t func_containing(uint64_t v) {          /* the game function a return address is inside of */
    if (!g_nva || v < g_va_sorted[0]) return 0;
    size_t lo = 0, hi = g_nva;
    while (lo + 1 < hi) { size_t m = (lo + hi) / 2; if (g_va_sorted[m] <= v) lo = m; else hi = m; }
    return v - g_va_sorted[lo] < (1u << 20) ? g_va_sorted[lo] : 0;
}
static void code_dump(void) {
    if (!g_cum || !g_tx_np) return;
    if (g_rets) {                                       /* functions seen on the guest stacks since the last dump */
        for (size_t i = 0; i < RETS_N; i++) {
            uint64_t v = atomic_load_explicit(&g_rets[i].key, memory_order_relaxed); if (!v) continue;
            uint32_t n = atomic_exchange_explicit(&g_rets[i].n, 0, memory_order_relaxed); if (!n) continue;
            uint64_t f = func_containing(v); if (!f) continue;
            cnt_addn(g_cum, CUM_N, f, n);
        }
    }
    size_t nf = 0;
    for (size_t i = 0; i < CUM_N; i++) if (g_cum[i].key) nf++;
    Cnt *v = malloc((nf ? nf : 1) * sizeof *v); if (!v) return;
    size_t k = 0;
    for (size_t i = 0; i < CUM_N; i++) if (g_cum[i].key) v[k++] = g_cum[i];
    qsort(v, nf, sizeof *v, cmp_cnt);
    if (nf > 16000) nf = 16000;
    uint8_t *h = malloc(nf * 4 + 4); if (!h) { free(v); return; }
    for (size_t i = 0; i < nf; i++) { uint32_t o = (uint32_t)(v[i].key - 0x140000000ull); memcpy(h + i * 4, &o, 4); }
    size_t used = 0;
    for (size_t i = 0; i < g_tx_np; i++) used += (g_tx_bits[i >> 3] >> (i & 7)) & 1;
    rt64_log("profile: code in use so far: %zu of %zu pages of %zu bytes (%.1f of %.1f MB), code at libmain+%#lx; %zu game functions sampled (most first, 4 bytes each: address - 0x140000000); for tools/lift64/code_order.py",
             used, g_tx_np, g_tx_pg, (double)used * g_tx_pg / 1048576.0, (double)g_tx_np * g_tx_pg / 1048576.0, (unsigned long)(g_tx_lo - g_tx_base), nf);
    b64_lines("code pages", g_tx_bits, (g_tx_np + 7) / 8);
    b64_lines("hot functions", h, nf * 4);
    free(h); free(v);
}
static void report(void) {
    uint32_t head = atomic_load_explicit(&g_head, memory_order_acquire);
    uint32_t n = head - g_tail;
    if (n > RING) { g_tail = head - RING; n = RING; }
    if (n < 50) return;
    g_nmod = 0; dl_iterate_phdr(phdr_cb, NULL);      /* libraries loaded since (vkd3d, the driver) */
    static Cnt games[1 << 16], runtime[1 << 14], threads[256], outpc[1 << 14], outcaller[1 << 14];
    memset(games, 0, sizeof games); memset(runtime, 0, sizeof runtime); memset(threads, 0, sizeof threads);
    memset(outpc, 0, sizeof outpc); memset(outcaller, 0, sizeof outcaller);
    uint32_t out_n = 0;
    uint32_t game_n = 0, rt_n = 0, other_n = 0;
    Mod *selfm = mod_of((uintptr_t)report);
    for (uint32_t k = 0; k < n; k++) {
        uint32_t i = (g_tail + k) & (RING - 1);
        uintptr_t pc = g_pc[i];
        cnt_add(threads, 256, (uint64_t)(uint32_t)g_tid[i] + 1);
        uint64_t va = guest_of(pc);
        if (g_cum) { uint64_t cv = va ? va : g_caller[i]; if (cv) cnt_add(g_cum, CUM_N, cv); }
        if (va) { game_n++; cnt_add(games, 1 << 16, va); continue; }
        out_n++;
        cnt_add(outpc, 1 << 14, (uint64_t)(pc & ~(uintptr_t)0xF));
        if (g_caller[i]) cnt_add(outcaller, 1 << 14, g_caller[i]);
        Mod *m = mod_of(pc);
        if (m && m == selfm) { rt_n++; cnt_add(runtime, 1 << 14, (uint64_t)(pc & ~(uintptr_t)0x3F)); continue; }
        if (m) m->n++; else other_n++;
    }
    g_tail = head;
    double pct = 100.0 / n;
    char line[1024]; int o;
    o = snprintf(line, sizeof line, "profile: %u samples; game code %.0f%%, runtime %.0f%%", n, game_n * pct, rt_n * pct);
    for (int pass = 0; pass < 8; pass++) {           /* the biggest other modules, in order */
        Mod *best = NULL;
        for (int m = 0; m < g_nmod; m++) if (g_mod[m].n && (!best || g_mod[m].n > best->n)) best = &g_mod[m];
        if (!best || best->n * pct < 1.0 || o > (int)sizeof line - 64) break;
        o += snprintf(line + o, sizeof line - o, ", %s %.0f%%", best->name, best->n * pct);
        best->n = 0;
    }
    if (other_n * pct >= 1.0) o += snprintf(line + o, sizeof line - o, ", other %.0f%%", other_n * pct);
    rt64_log("%s", line);
    qsort(threads, 256, sizeof *threads, cmp_cnt);
    o = snprintf(line, sizeof line, "profile: threads");
    for (int t = 0; t < 8 && threads[t].n && o < (int)sizeof line - 64; t++) {
        int tid = (int)threads[t].key - 1; char comm[32] = "?", p[64];
        snprintf(p, sizeof p, "/proc/self/task/%d/comm", tid);
        FILE *f = fopen(p, "r"); if (f) { if (fgets(comm, sizeof comm, f)) comm[strcspn(comm, "\n")] = 0; fclose(f); }
        o += snprintf(line + o, sizeof line - o, " %s(%d) %.0f%%", comm, tid, threads[t].n * pct);
    }
    rt64_log("%s", line);
    qsort(games, 1 << 16, sizeof *games, cmp_cnt);
    o = snprintf(line, sizeof line, "profile: top game functions");
    for (int t = 0; t < 15 && games[t].n && o < (int)sizeof line - 32; t++)
        o += snprintf(line + o, sizeof line - o, " %llX %.1f%%", (unsigned long long)games[t].key, games[t].n * pct);
    rt64_log("%s", line);
    qsort(runtime, 1 << 14, sizeof *runtime, cmp_cnt);
    o = snprintf(line, sizeof line, "profile: top runtime code");
    for (int t = 0; t < 10 && runtime[t].n && o < (int)sizeof line - 80; t++) {   /* dladdr for these few only */
        Dl_info di; uintptr_t a = (uintptr_t)runtime[t].key;
        const char *nm = dladdr((void *)a, &di) && di.dli_sname ? di.dli_sname : NULL;
        if (nm) o += snprintf(line + o, sizeof line - o, " %s %.1f%%", nm, runtime[t].n * pct);
        else o += snprintf(line + o, sizeof line - o, " +%#lx %.1f%%", (unsigned long)(a - (selfm ? selfm->lo : 0)), runtime[t].n * pct);
    }
    rt64_log("%s", line);
    if (out_n * pct >= 5.0) {
        /* time outside game code, by function (dladdr on the busiest addresses, merged by name) */
        qsort(outpc, 1 << 14, sizeof *outpc, cmp_cnt);
        struct { char name[64]; uint32_t n; } fn[24]; int nfn = 0;
        for (int t = 0; t < 200 && outpc[t].n; t++) {
            Dl_info di; char nm[64]; uintptr_t a = (uintptr_t)outpc[t].key;
            Mod *m = mod_of(a);
            if (dladdr((void *)a, &di) && di.dli_sname) snprintf(nm, sizeof nm, "%s:%s", base_name(di.dli_fname), di.dli_sname);
            else if (m) snprintf(nm, sizeof nm, "%s", m->name);
            else map_name(a, nm, sizeof nm);
            int k = 0; while (k < nfn && strcmp(fn[k].name, nm)) k++;
            if (k == nfn) { if (nfn == 24) continue; snprintf(fn[nfn].name, sizeof fn[nfn].name, "%s", nm); fn[nfn].n = 0; nfn++; }
            fn[k].n += outpc[t].n;
        }
        for (int a = 0; a < nfn; a++) for (int b = a + 1; b < nfn; b++) if (fn[b].n > fn[a].n) { __typeof__(fn[0]) x = fn[a]; fn[a] = fn[b]; fn[b] = x; }
        o = snprintf(line, sizeof line, "profile: outside game code (%.0f%%) by function:", out_n * pct);
        for (int k = 0; k < nfn && k < 10 && o < (int)sizeof line - 80; k++)
            if (fn[k].n * pct >= 0.5) o += snprintf(line + o, sizeof line - o, " %s %.1f%%", fn[k].name, fn[k].n * pct);
        rt64_log("%s", line);
        qsort(outcaller, 1 << 14, sizeof *outcaller, cmp_cnt);
        o = snprintf(line, sizeof line, "profile: game functions behind that time:");
        for (int t = 0; t < 12 && outcaller[t].n && o < (int)sizeof line - 32; t++)
            o += snprintf(line + o, sizeof line - o, " %llX %.1f%%", (unsigned long long)outcaller[t].key, outcaller[t].n * pct);
        rt64_log("%s", line);
    }
}

static void *reporter(void *arg) {
    (void)arg;
    for (int nrep = 1;; nrep++) {
        struct timespec ts = { 20, 0 }; nanosleep(&ts, NULL); report();
        if (nrep == 9 || nrep == 18 || nrep == 30) {    /* 3, 6 and 10 minutes */
            pthread_mutex_lock(&g_tx_mu); size_t back; if (g_tx_np) tx_scan(&back); code_dump(); pthread_mutex_unlock(&g_tx_mu);
        }
    }
    return NULL;
}

static int g_prof_on;
/* per-thread CPU-time timer for the calling thread (k32_thread.c calls this from each new thread) */
void rt64_prof_thread(void) {
    if (!g_prof_on) return;
    timer_t tm; struct sigevent se; memset(&se, 0, sizeof se);
    se.sigev_notify = 4 /* SIGEV_THREAD_ID */; se.sigev_signo = SIGPROF;
#ifdef sigev_notify_thread_id
    se.sigev_notify_thread_id = (pid_t)syscall(SYS_gettid);
#else
    se._sigev_un._tid = (pid_t)syscall(SYS_gettid);
#endif
    {   pthread_attr_t at; void *base = NULL; size_t size = 0;
        if (!pthread_getattr_np(pthread_self(), &at)) {
            int32_t me = (int32_t)syscall(SYS_gettid); int done = 0;
            if (!pthread_attr_getstack(&at, &base, &size) && base && size) {
                for (int k = 0; k < 256 && !done; k++)          /* a reused thread id: replace its range */
                    if (atomic_load(&g_stk[k].tid) == me) {
                        atomic_store(&g_stk[k].tid, -1);
                        g_stk[k].lo = (uintptr_t)base; g_stk[k].hi = (uintptr_t)base + size;
                        atomic_store_explicit(&g_stk[k].tid, me, memory_order_release); done = 1;
                    }
                for (int k = 0; k < 256 && !done; k++) {
                    int32_t z = 0;
                    if (atomic_compare_exchange_strong(&g_stk[k].tid, &z, -1)) {
                        g_stk[k].lo = (uintptr_t)base; g_stk[k].hi = (uintptr_t)base + size;
                        atomic_store_explicit(&g_stk[k].tid, me, memory_order_release);
                        done = 1;
                    }
                }
            }
            pthread_attr_destroy(&at);
        }
    }
    if (timer_create(CLOCK_THREAD_CPUTIME_ID, &se, &tm)) return;
    struct itimerspec it = { { 0, 2000000 }, { 0, 2000000 } };
    timer_settime(tm, 0, &it, NULL);
}

void rt64_prof_start(void) {
    static int started;
    if (started++) return;
    g_nby = rt64_nfuncs;
    g_by = malloc(g_nby * sizeof *g_by);
    if (!g_by) { g_nby = 0; return; }
    for (size_t i = 0; i < g_nby; i++) { g_by[i].host = (uintptr_t)rt64_funcs[i].fn; g_by[i].va = rt64_funcs[i].va; }
    qsort(g_by, g_nby, sizeof *g_by, cmp_host);
    g_lo = g_nby ? g_by[0].host : 0;
    g_hi = g_nby ? g_by[g_nby - 1].host + (1u << 16) : 0;
    pthread_mutex_lock(&g_tx_mu);
    if (tx_init()) {                             /* 0.1.135: which code runs (see rt64_code_report) */
        g_cum = calloc(CUM_N, sizeof *g_cum);
        g_va_sorted = malloc(rt64_nfuncs * sizeof *g_va_sorted);
        if (g_va_sorted) { for (size_t i = 0; i < rt64_nfuncs; i++) g_va_sorted[i] = rt64_funcs[i].va; qsort(g_va_sorted, rt64_nfuncs, sizeof *g_va_sorted, cmp_u64); g_nva = rt64_nfuncs; }
        g_rets = calloc(RETS_N, sizeof *g_rets);
        if (g_tx_path[0]) { int fd = open(g_tx_path, O_RDONLY | O_CLOEXEC); if (fd >= 0) { posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED); close(fd); } }
        madvise((void *)g_tx_lo, g_tx_hi - g_tx_lo, MADV_RANDOM);
        size_t back; tx_scan(&back);
        rt64_log("profile: tracking which of libmain's %.0f MB of code runs (read-ahead off for it while the profiler is on)", (double)(g_tx_hi - g_tx_lo) / 1048576.0);
    }
    pthread_mutex_unlock(&g_tx_mu);
    struct sigaction sa; memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_prof; sa.sa_flags = SA_SIGINFO | SA_RESTART; sigemptyset(&sa.sa_mask);
    sigaction(SIGPROF, &sa, NULL);
    g_prof_on = 1;
    rt64_prof_thread();                          /* this (start-up) thread; later ones as they start */
    pthread_t t; if (!pthread_create(&t, NULL, reporter, NULL)) pthread_detach(t);
    rt64_log("profile: sampling every 2 ms of CPU time; a summary every 20 s (%zu game functions)", g_nby);
}
