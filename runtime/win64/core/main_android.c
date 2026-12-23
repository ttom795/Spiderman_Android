/* Android entry (SDL_main), the device counterpart of main_host.c.
 *
 * GameActivity starts SDL with argv[1] = the game folder StartActivity
 * checked, and sets the GPU driver variables; the settings are fixed
 * (port_settings.c). Layout on the device:
 *   <folder>/Spider-Man.exe, asset_archive/...   the user's game
 *   <folder>/port/log.txt                        launch log; the runtime appends
 *   <folder>/port/save/                          saves, registry.reg, dxvk caches
 * Same start-up order as main_host.c. */
#include "core_int.h"
#include "port_settings.h"
#include <stdatomic.h>
#include <unistd.h>
#include <sys/stat.h>
#include <dirent.h>
#include <strings.h>
#include <SDL.h>
#include <signal.h>
#include <ucontext.h>
#include <sys/resource.h>
#include <dlfcn.h>
#include <errno.h>

const char *rt64_game_dir = ".";
const char *rt64_save_dir = "./save";
#define PORT_VERSION_NAME "0.1.140"
const char *port_version(void) { return PORT_VERSION_NAME; }   /* runtime/startup/start_log.c */

extern void     (*k32_thread_attach)(size_t) __attribute__((weak));
extern void     (*k32_thread_detach)(void) __attribute__((weak));
extern uint64_t (*k32_guest_call)(uint64_t, int, const uint64_t *) __attribute__((weak));
extern void    *(*k32_local_alloc)(size_t) __attribute__((weak));
extern void     (*k32_local_free)(void *) __attribute__((weak));
extern void     (*k32_exit)(int) __attribute__((weak));
void k32_init(const char *, const char *, const char *) __attribute__((weak));
extern const W64Shim w64_d3dc_shims[] __attribute__((weak));
void vreg_init(const char *) __attribute__((weak));
int  eh_register_image(uint64_t base, uint64_t size) __attribute__((weak));
void eh_set_log(void (*log)(const char *fmt, ...)) __attribute__((weak));
extern const W64Shim eh_shims[] __attribute__((weak));
int  jni64_start_allowed(void);   /* jni64.c: signing-certificate backstop */

/* ---- crash report: the signal, the faulting address, where the host was, and the last
 * guest functions entered on this thread, written to port/log.txt; then the default action. */
int  rt64_log_fd(void);
void rt64_dump_trace(void);
void rt64_crash_guest_stack(int fd);
static void put(int fd, const char *s) { size_t n = strlen(s); while (n) { ssize_t w = write(fd, s, n); if (w <= 0) break; s += w; n -= (size_t)w; } }
static void hex(char *o, uint64_t v) { static const char H[] = "0123456789abcdef"; o[0] = '0'; o[1] = 'x';
    for (int i = 0; i < 16; i++) o[2 + i] = H[(v >> (60 - 4 * i)) & 15]; o[18] = 0; }
static uint64_t g_lib_base;
int rt64_pf_fault(void *addr);   /* core/virt.c: 0.1.140 write-protected page-file chunks */
static void on_crash(int sig, siginfo_t *si, void *uc_) {
    if (sig == SIGSEGV && si->si_code == SEGV_ACCERR && rt64_pf_fault(si->si_addr)) return;   /* the write is retried */
    int fd = rt64_log_fd(); char a[20], b[20], c[20];
    hex(a, (uint64_t)(uintptr_t)si->si_addr);
#if defined(__aarch64__)
    hex(b, ((ucontext_t *)uc_)->uc_mcontext.pc);
#elif defined(__x86_64__)
    hex(b, (uint64_t)((ucontext_t *)uc_)->uc_mcontext.gregs[REG_RIP]);
#else
    hex(b, 0); (void)uc_;
#endif
    put(fd, "[rt64] CRASH: signal "); put(fd, sig == SIGSEGV ? "SIGSEGV" : sig == SIGBUS ? "SIGBUS" : sig == SIGILL ? "SIGILL" :
        sig == SIGFPE ? "SIGFPE" : sig == SIGABRT ? "SIGABRT" : "?");
    put(fd, ", fault address "); put(fd, a); put(fd, ", host pc "); put(fd, b);
    hex(c, g_lib_base); put(fd, ", libmain.so base "); put(fd, c); put(fd, "\n");
#if defined(__aarch64__)
    {   /* 0.1.117: lr and the frame-pointer chain as libmain offsets, written before anything that can hang
         * (0.1.116's report stopped after the first line: the guest trace below never came out) */
        const mcontext_t *mc = &((ucontext_t *)uc_)->uc_mcontext;
        uint64_t sp = mc->sp, fp = mc->regs[29];
        put(fd, "[rt64] CRASH: lr "); hex(a, mc->regs[30] - g_lib_base); put(fd, a); put(fd, ", frames");
        for (int i = 0; i < 24 && fp >= sp && fp < sp + (1u << 20) && !(fp & 15); i++) {
            uint64_t nfp = ((const uint64_t *)(uintptr_t)fp)[0], ret = ((const uint64_t *)(uintptr_t)fp)[1];
            put(fd, " "); hex(a, ret - g_lib_base); put(fd, a);
            if (nfp <= fp) break;
            fp = nfp;
        }
        put(fd, " (libmain offsets)\n");
    }
#endif
    rt64_crash_guest_stack(fd);              /* 0.1.117: the game's call chain, lock-free */
    rt64_dump_trace();                       /* not async-signal-safe, but we are going down anyway */
    signal(sig, SIG_DFL); raise(sig);
}
static void install_crash_handler(void) {
    Dl_info di; if (dladdr((void *)install_crash_handler, &di)) g_lib_base = (uint64_t)(uintptr_t)di.dli_fbase;
    static char altstack[64 * 1024];
    stack_t ss = { .ss_sp = altstack, .ss_size = sizeof altstack, .ss_flags = 0 }; sigaltstack(&ss, NULL);
    struct sigaction sa; memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_crash; sa.sa_flags = SA_SIGINFO | SA_ONSTACK; sigemptyset(&sa.sa_mask);
    int sigs[] = { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT };
    for (unsigned i = 0; i < sizeof sigs / sizeof *sigs; i++) sigaction(sigs[i], &sa, NULL);
}
/* 0.1.140: the page file's write-protected chunks need our SIGSEGV handler (rt64_pf_fault). If a library loaded
 * later replaced it, put ours back (core/virt.c's manager thread checks every few seconds). */
void rt64_crash_handler_check(void) {
    struct sigaction cur; memset(&cur, 0, sizeof cur);
    if (sigaction(SIGSEGV, NULL, &cur) || ((cur.sa_flags & SA_SIGINFO) && cur.sa_sigaction == on_crash)) return;
    struct sigaction sa; memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_crash; sa.sa_flags = SA_SIGINFO | SA_ONSTACK; sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    static int said; if (!said++) rt64_log("crash handler: SIGSEGV handler had been replaced by another library; ours is back (needed by the page file)");
}
static long rss_mb(void) { FILE *f = fopen("/proc/self/statm", "r"); long a = 0, r = 0; if (f) { if (fscanf(f, "%ld %ld", &a, &r) != 2) r = 0; fclose(f); }
    return r * (sysconf(_SC_PAGESIZE) / 1024) / 1024; }

/* A memory line every 5 seconds while the game runs (only when something moved by 32 MB or
 * more, and at least every 30 s): Android's low-memory killer stops the process with SIGKILL,
 * which nothing can log, so the last of these lines shows how close it was. */
uint64_t br12_mem_total(void) __attribute__((weak));
void br12_vk_report(void) __attribute__((weak));   /* d3d12_bridge.c: live Vulkan memory by size */
void rt64_virt_report(void);
/* major page faults of the process so far (field 10 of /proc/self/stat after the command name):
 * pages read back from flash. 0.1.61: the in-game stalls had idle CPU and idle GPU. */
/* 0.1.66: the lifted game code (~234 MB of libmain.so) moved into anonymous memory.
 * In the 0.1.65 log the multi-second frames were the main thread blocked in the kernel
 * (state D, lock_page_maybe_drop_mmap) on file pages with the PC inside libmain's code: with
 * ~500 MB free, Android drops code pages and every frame reads them back from flash. Anonymous
 * copies go to zRAM instead when cold, which reads back far faster than flash. One copy at start-up
 * (the whole segment is read once); the addresses do not change. RT64_ANON_CODE=0 leaves it file-backed. */
#include <link.h>
#include <sys/mman.h>
static int anon_code_phdr(struct dl_phdr_info *info, size_t sz, void *arg) {
    (void)sz;
    uintptr_t self = (uintptr_t)arg;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
        if (ph->p_type != PT_LOAD || !(ph->p_flags & PF_X)) continue;
        uintptr_t lo = info->dlpi_addr + ph->p_vaddr, hi = lo + ph->p_memsz;
        if (self < lo || self >= hi) continue;
        long pg = sysconf(_SC_PAGESIZE);
        lo &= ~(uintptr_t)(pg - 1); hi = (hi + pg - 1) & ~(uintptr_t)(pg - 1);
        size_t n = hi - lo;
        uint8_t *m = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (m == MAP_FAILED) { rt64_log("anon code: mmap %zu MB failed (errno %d)", n >> 20, errno); return 1; }
        madvise((void *)lo, n, MADV_SEQUENTIAL);
        memcpy(m, (void *)lo, n);
        madvise((void *)lo, n, MADV_NORMAL);
        __builtin___clear_cache((char *)m, (char *)m + n);
        if (mprotect(m, n, PROT_READ | PROT_EXEC)) { rt64_log("anon code: mprotect failed (errno %d)", errno); munmap(m, n); return 1; }
        /* atomic swap: the same bytes at the same address, so threads already running in it carry on */
        if (mremap(m, n, n, MREMAP_MAYMOVE | MREMAP_FIXED, (void *)lo) == MAP_FAILED) {
            rt64_log("anon code: mremap failed (errno %d)", errno); munmap(m, n); return 1;
        }
        return 1;
    }
    return 0;
}
static void anon_code(void) {
    /* 0.1.67: off by default. Log a506d128 (0.1.66): no fewer stalls, and the ~223 MB of extra anonymous
       memory pushed zRAM down to ~365 MB free. RT64_ANON_CODE=1 turns it on. */
    const char *e = getenv("RT64_ANON_CODE");
    if (!e || *e != '1') return;
    dl_iterate_phdr(anon_code_phdr, (void *)(uintptr_t)&anon_code);
}

static unsigned long long majflt_now(void) {
    char b[1024]; FILE *f = fopen("/proc/self/stat", "r"); if (!f) return 0;
    size_t n = fread(b, 1, sizeof b - 1, f); fclose(f); b[n] = 0;
    char *q = strrchr(b, ')'); if (!q) return 0;
    /* after ") ": state(3) ppid pgrp session tty_nr tpgid flags minflt cminflt majflt(12). 0.1.61-0.1.65 read
       field 13 (cmajflt, always 0) by an off-by-one, so "pages read back 0/s" was wrong. */
    unsigned long long v = 0;
    if (sscanf(q + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %llu", &v) != 1) v = 0;
    return v;
}
/* 0.1.135: which threads read pages back from storage, and how much CPU they used. TJ's 0.1.134 log: 12-15k pages
 * a second for the whole process, only about 1k of them on the render thread, and the render thread waiting half
 * of every 20 s for the main thread. One line every 20 s: the six threads with the most (name/tid: pages read
 * back, CPU seconds). Reads /proc/self/task/<tid>/stat only (never smaps: that stalls the game's page faults). */
#include <fcntl.h>
typedef struct { int tid; unsigned long long mj, cpu; char nm[20]; } TFlt;
static int tflt_cmp(const void *a, const void *b) {
    const TFlt *x = a, *y = b; return x->mj < y->mj ? 1 : x->mj > y->mj ? -1 : (x->cpu < y->cpu) - (x->cpu > y->cpu);
}
static void thread_fault_report(double secs) {
    enum { TN = 512 };
    static TFlt prev[TN]; static int nprev = -1;
    static TFlt cur[TN], dl[TN];
    int nc = 0;
    DIR *d = opendir("/proc/self/task"); if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) && nc < TN) {
        if (de->d_name[0] < '0' || de->d_name[0] > '9') continue;
        char p[64], b[600]; snprintf(p, sizeof p, "/proc/self/task/%s/stat", de->d_name);
        int fd = open(p, O_RDONLY | O_CLOEXEC); if (fd < 0) continue;
        ssize_t n = read(fd, b, sizeof b - 1); close(fd); if (n <= 0) continue; b[n] = 0;
        char *l = strchr(b, '('), *r = strrchr(b, ')'); if (!l || !r || r <= l) continue;
        size_t k = (size_t)(r - l - 1); if (k > sizeof cur[0].nm - 1) k = sizeof cur[0].nm - 1;
        unsigned long long mj = 0, ut = 0, st = 0;
        /* after ") ": state ppid pgrp session tty_nr tpgid flags minflt cminflt majflt cmajflt utime stime */
        if (sscanf(r + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %llu %*u %llu %llu", &mj, &ut, &st) != 3) continue;
        memcpy(cur[nc].nm, l + 1, k); cur[nc].nm[k] = 0;
        cur[nc].tid = atoi(de->d_name); cur[nc].mj = mj; cur[nc].cpu = ut + st; nc++;
    }
    closedir(d);
    if (nprev >= 0) {
        unsigned long long tot = 0; int nd = 0;
        for (int i = 0; i < nc; i++) {
            unsigned long long m0 = 0, c0 = 0;
            for (int j = 0; j < nprev; j++) if (prev[j].tid == cur[i].tid) { m0 = prev[j].mj; c0 = prev[j].cpu; break; }
            dl[nd] = cur[i]; dl[nd].mj = cur[i].mj - m0; dl[nd].cpu = cur[i].cpu - c0; tot += dl[nd].mj; nd++;
        }
        qsort(dl, (size_t)nd, sizeof dl[0], tflt_cmp);
        long hz = sysconf(_SC_CLK_TCK); if (hz <= 0) hz = 100;
        char line[900]; int o = snprintf(line, sizeof line, "pages read back by thread in %.0f s (all threads %llu; pages, CPU s):", secs, tot);
        for (int i = 0; i < nd && i < 6 && o < (int)sizeof line - 64; i++)
            o += snprintf(line + o, sizeof line - o, " %s/%d %llu, %.1f;", dl[i].nm, dl[i].tid, dl[i].mj, (double)dl[i].cpu / hz);
        rt64_log("%s", line);
    }
    memcpy(prev, cur, sizeof cur[0] * (size_t)nc); nprev = nc;
}
static long meminfo_mb(const char *key) {
    FILE *f = fopen("/proc/meminfo", "r"); char line[128]; long v = -1; size_t n = strlen(key);
    if (!f) return -1;
    while (fgets(line, sizeof line, f)) if (!strncmp(line, key, n) && line[n] == ':') { v = atol(line + n + 1) / 1024; break; }
    fclose(f); return v;
}
/* The GPU memory this process really holds, from the Adreno kernel driver (sysfs; -1 if
 * Android does not let the app read it). The D3D12 figure only counts what was created. */
static long kgsl_mb(void) {
    static const char *const names[] = { "gpumem_mapped", "gpumem_unmapped" };
    long total = -1;
    for (int i = 0; i < 2; i++) {
        char p[96]; snprintf(p, sizeof p, "/sys/class/kgsl/kgsl/proc/%d/%s", (int)getpid(), names[i]);
        FILE *f = fopen(p, "r");
        if (!f) continue;
        unsigned long long v = 0;
        if (fscanf(f, "%llu", &v) == 1) total = (total < 0 ? 0 : total) + (long)(v >> 20);
        fclose(f);
    }
    return total;
}
static void *mem_watch(void *arg) {
    (void)arg;
    long last_rss = -1000, last_avail = -1000, last_gpu = -1000; int quiet = 0;
    unsigned long long flt_last = majflt_now(); struct timespec flt_t0; clock_gettime(CLOCK_MONOTONIC, &flt_t0);
    int secs = 0;
    for (;;) {
        /* 0.1.76: every second for the first minute (0.1.75 was killed for low memory ~8 s in with no trace) */
        int early = secs < 60;
        sleep(early ? 1 : 5); secs += early ? 1 : 5;
        /* log.txt synced every 5 s from this thread (not from the writers): a copy taken while the
         * game runs on the SD card otherwise shows only the first lines */
        { int lfd = rt64_log_fd(); if (lfd > 2) fsync(lfd); }
        { void rt64_hot_code_keep(void); rt64_hot_code_keep(); }   /* 0.1.137 (prof.c) */
        if (secs % 5 == 0) { static int wl_tick; if (++wl_tick >= 4) { wl_tick = 0; void rt64_wait_report(double); rt64_wait_report(20.0); thread_fault_report(20.0); void rt64_code_report(double); rt64_code_report(20.0); void rt64_pf_report(double); rt64_pf_report(20.0); void rt64_ws_report(double); rt64_ws_report(20.0); void rt64_clock_report(double); rt64_clock_report(20.0);
            /* 0.1.139: GPU memory by kind once a minute (it grew ~350 MB during gameplay in 0.1.138 with no report after 142 s) */
            static int gm_tick; if (++gm_tick >= 3) { gm_tick = 0; void br12_mem_report(const char *) __attribute__((weak)); if (br12_mem_report) br12_mem_report("this minute"); } } }
        long rss = rss_mb(), avail = meminfo_mb("MemAvailable"), swap = meminfo_mb("SwapFree");
        long gpu = br12_mem_total ? (long)(br12_mem_total() >> 20) : -1;
        /* one short line every 30 s or on a 128 MB change (0.1.36: the 5-second smaps/Vulkan reports were
         * too much: reading /proc/self/smaps stalls the game's page faults) */
        if (early || labs(rss - last_rss) >= 128 || labs(avail - last_avail) >= 128 || labs(gpu - last_gpu) >= 128 || ++quiet >= 6) {
            long real = kgsl_mb();
            unsigned long long flt = majflt_now(); struct timespec t1; clock_gettime(CLOCK_MONOTONIC, &t1);
            double dt = (double)(t1.tv_sec - flt_t0.tv_sec) + (t1.tv_nsec - flt_t0.tv_nsec) * 1e-9;
            long fps_flt = dt > 0.5 ? (long)((double)(flt - flt_last) / dt) : 0;
            flt_last = flt; flt_t0 = t1;
            if (real >= 0)
                rt64_log("memory: process %ld MB, GPU in use %ld MB (D3D12 created %ld MB), system available %ld MB, swap free %ld MB, pages read back %ld/s",
                         rss, real, gpu, avail, swap, fps_flt);
            else
                rt64_log("memory: process %ld MB, GPU (D3D12 created) %ld MB, system available %ld MB, swap free %ld MB, pages read back %ld/s", rss, gpu, avail, swap, fps_flt);
            if (getenv("RT64_MEM_DETAIL")) { rt64_virt_report(); if (br12_vk_report) br12_vk_report(); }
            { void br12_desc_report(void) __attribute__((weak)); if (br12_desc_report) br12_desc_report(); }   /* 0.1.100 */
            { void br12_geo_report(void) __attribute__((weak)); if (br12_geo_report) br12_geo_report(); }   /* 0.1.103 */
            { void rt64_lowlod_report(void); rt64_lowlod_report(); }   /* 0.1.108 */
            {   /* 0.1.114: archive reads and how much of them left the file cache at once (k32_file.c) */
                extern _Atomic unsigned long long rt64_io_dropped, rt64_io_read, rt64_io_pfdirect;
                static unsigned long long rd0, dr0, pd0; static struct timespec io_t0;
                unsigned long long rd = rt64_io_read, dr = rt64_io_dropped, pd = rt64_io_pfdirect; struct timespec t2; clock_gettime(CLOCK_MONOTONIC, &t2);
                double d = io_t0.tv_sec ? (double)(t2.tv_sec - io_t0.tv_sec) + (t2.tv_nsec - io_t0.tv_nsec) * 1e-9 : 0;
                if (d > 0.5 && rd > rd0)
                    rt64_log("archives: read %.1f MB/s, %.1f MB/s of it dropped from the file cache at once, %.1f MB/s written straight into the page file; file cache now %ld MB",
                             (double)(rd - rd0) / d / 1048576.0, (double)(dr - dr0) / d / 1048576.0, (double)(pd - pd0) / d / 1048576.0, meminfo_mb("Cached"));
                rd0 = rd; dr0 = dr; pd0 = pd; io_t0 = t2;
            }
            { static int pool_tick; static int prep = -1; if (prep < 0) { const char *e = getenv("RT64_POOL_REPORT"); prep = !(e && *e == '0'); }
              if (prep && !early && ++pool_tick >= 2) { pool_tick = 0; void rt64_pool_report(void); rt64_pool_report(); } }   /* 0.1.102 */
            last_rss = rss; last_avail = avail; last_gpu = gpu; quiet = 0;
        }
    }
    return NULL;
}

static void hook_attach(size_t n) { if (!rt64_thread_current()) rt64_thread_attach(n); }
static void hook_detach(void) { rt64_thread_detach(rt64_thread_current()); }
static void *hook_alloc(size_t n) { return rt64_heap_alloc(NULL, 0, n); }
static void hook_free(void *p) { rt64_heap_free(NULL, p); }
static void hook_exit(int code) { rt64_log("process exit %d", code); fflush(NULL); _exit(code & 0xFF); }

/* case-insensitive lookup of a file directly in a folder (the user's copy may be "spider-man.exe") */
static int find_ci(const char *dir, const char *name, char *out, size_t n) {
    DIR *d = opendir(dir); if (!d) return 0;
    struct dirent *e; int ok = 0;
    while ((e = readdir(d))) if (!strcasecmp(e->d_name, name)) { snprintf(out, n, "%s/%s", dir, e->d_name); ok = 1; break; }
    closedir(d); return ok;
}

__attribute__((visibility("default"))) int SDL_main(int argc, char **argv) {
    static char save[1100], logp[1100], port[1100], exe[1200];
    if (argc < 2 || !argv[1] || !*argv[1]) { SDL_Log("spiderman: no game folder"); return 1; }
    rt64_game_dir = argv[1];
    snprintf(port, sizeof port, "%s/port", rt64_game_dir); mkdir(port, 0755);
    snprintf(save, sizeof save, "%s/save", port); mkdir(save, 0755);
    snprintf(logp, sizeof logp, "%s/log.txt", port);
    rt64_save_dir = save;
    setenv("RT64_LOG", logp, 1);                                  /* the runtime appends to the launch log */
    install_crash_handler();
    port_settings_apply();
    if (!getenv("DXVK_STATE_CACHE_PATH")) setenv("DXVK_STATE_CACHE_PATH", save, 1);
    if (!getenv("DXVK_LOG_PATH")) setenv("DXVK_LOG_PATH", port, 1);
    if (!getenv("DXVK_LOG_LEVEL")) setenv("DXVK_LOG_LEVEL", "warn", 1);
    /* vkd3d-proton (D3D12) appends its warnings and errors to the same log.txt */
    if (!getenv("VKD3D_LOG_FILE")) setenv("VKD3D_LOG_FILE", logp, 1);
    if (!getenv("VKD3D_DEBUG")) setenv("VKD3D_DEBUG", "warn", 1);
    if (!getenv("VKD3D_SHADER_DEBUG")) setenv("VKD3D_SHADER_DEBUG", "err", 1);   /* its DXBC warnings are noise */
    /* vkd3d-proton's pipeline cache: its default is the working directory, which is not
     * writable here ("Failed to open stream archive write file"). It goes on internal
     * storage: vkd3d maps the cache file to read it back, and mmap fails on the SD card
     * ("Failed to map read-only cache"), so every run used to rebuild every pipeline. */
    if (!getenv("VKD3D_SHADER_CACHE_PATH")) {
        static char vc[1100];
        const char *in = SDL_AndroidGetInternalStoragePath();
        if (in) { snprintf(vc, sizeof vc, "%s/vkd3d", in); mkdir(vc, 0755); }
        setenv("VKD3D_SHADER_CACHE_PATH", in ? vc : save, 1);
    }
    /* Turnip's (Mesa's) own compiled-shader cache: off unless it has a directory (Android has no
     * $HOME/.cache). With it, pipelines vkd3d makes again on the next run skip the ir3 compiler. */
    if (!getenv("MESA_SHADER_CACHE_DIR")) {
        static char mc[1100];
        const char *in = SDL_AndroidGetInternalStoragePath();
        if (in) {
            snprintf(mc, sizeof mc, "%s/mesa_cache", in); mkdir(mc, 0755);
            setenv("MESA_SHADER_CACHE_DIR", mc, 1);
            setenv("MESA_SHADER_CACHE_MAX_SIZE", "256M", 0);
            setenv("MESA_SHADER_CACHE_DISABLE", "false", 1);
        }
    }
    /* the laid-out exe on internal storage, mapped instead of copied (loader.c) */
    if (!getenv("RT64_IMAGE_CACHE")) {
        const char *in = SDL_AndroidGetInternalStoragePath();
        static char img[1100];
        if (in) { snprintf(img, sizeof img, "%s/image.bin", in); setenv("RT64_IMAGE_CACHE", img, 1); }
    }
    /* Page file for the game's big memory pools (core/virt.c): in the app's own storage (internal
     * flash: ext4/f2fs, sparse files and hole punching). Its size is RT64_PAGEFILE_MB (port_settings.c). */
    if (!getenv("RT64_PAGEFILE_DIR")) {
        const char *in = SDL_AndroidGetInternalStoragePath();
        if (in) setenv("RT64_PAGEFILE_DIR", in, 1);
    }
    /* 0.1.115: rewritten model sizes for the smaller toc (game_lowlod.c), in the app's own storage */
    if (!getenv("RT64_LOWLOD_CACHE")) {
        const char *in = SDL_AndroidGetInternalStoragePath();
        if (in) { char cp[1200]; snprintf(cp, sizeof cp, "%s/lowlod_sizes", in); setenv("RT64_LOWLOD_CACHE", cp, 1); }
    }
    { void rt64_code_drop_now(void); rt64_code_drop_now(); }   /* 0.1.136 (prof.c) */
    port_settings_log(rt64_log);

    if (!jni64_start_allowed()) return 0;                         /* confirmed re-signed copy: refused, logged */

    rt64_log("Spider-Man Recompiled %s: game folder %s", PORT_VERSION_NAME, rt64_game_dir);
    if (!find_ci(rt64_game_dir, "Spider-Man.exe", exe, sizeof exe)) { rt64_log("Spider-Man.exe not found"); return 1; }

    rt64_shims_init();
    rt64_register_shims(w64_d3dc_shims, RT64_PRIO_REAL);
    rt64_register_shims_ex(eh_shims, RT64_PRIO_REAL, W64_FLOAT_ARGS);
    if (eh_set_log) eh_set_log(rt64_log);
    if (&k32_thread_attach) { k32_thread_attach = hook_attach; k32_thread_detach = hook_detach; }
    if (&k32_guest_call) k32_guest_call = rt64_call_guest;
    if (&k32_local_alloc) k32_local_alloc = hook_alloc;
    if (&k32_local_free) k32_local_free = hook_free;
    if (&k32_exit) k32_exit = hook_exit;
    if (k32_init) k32_init(rt64_game_dir, rt64_save_dir, logp);
    rt64_log("start-up: kernel32 ready; reading the registry");
    if (vreg_init) vreg_init(rt64_save_dir);
    rt64_log("start-up: registry ready");

    rt64_log("start-up: loading the image (process RSS %ld MB)", rss_mb());
    if (rt64_load_image(exe)) { rt64_log("start-up: could not map Spider-Man.exe"); return 1; }
    rt64_log("start-up: image loaded (process RSS %ld MB)", rss_mb());
    if (eh_register_image) eh_register_image(rt64_image.base, rt64_image.size);
    rt64_process_init();
    rt64_thread_attach(0);
    rt64_log("start-up: PEB %p, main thread TEB %p", (void *)rt64_peb, (void *)rt64_thread_current()->teb);
    if (rt64_image.tls_callbacks_va) {
        for (uint64_t *cb = (uint64_t *)(uintptr_t)rt64_image.tls_callbacks_va; *cb; cb++) {
            uint64_t a[3] = { rt64_image.base, 1, 0 };
            rt64_call_guest(*cb, 3, a);
        }
    }
    { pthread_t t; if (!pthread_create(&t, NULL, mem_watch, NULL)) pthread_detach(t); }
    rt64_log("start-up: entry point %#llx", (unsigned long long)rt64_image.entry);
    anon_code();
    { void rt64_settings_scan_start(void); rt64_settings_scan_start(); }   /* 0.1.73: streaming / camera settings diagnostic (core/virt.c) */
    { void rt64_mark_main(void); rt64_mark_main(); }   /* main-thread wait log + freeze detector (core/threads.c) */
    { void rt64_pin_fast(const char *); rt64_pin_fast("main game"); }
    uint64_t r = rt64_call_guest(rt64_image.entry, 0, NULL);
    rt64_log("start-up: entry point returned %llu", (unsigned long long)r);
    fflush(NULL);
    return (int)(r & 0xFF);
}
