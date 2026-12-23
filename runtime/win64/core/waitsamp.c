/* 0.1.137: what the threads that set the frame rate wait on.
 *
 * TJ's 0.1.136 log (896b3cfc): in 20 s of play the main game thread used ~4 s of CPU, waited ~3-4 s on other
 * threads ("main thread waits") and took ~100k page faults that read from storage; the other ~12 s it was blocked
 * in the kernel. Which memory those waits were for decides the fix, and Android gives an app no fault addresses.
 *
 * A sampler thread reads /proc/self/task/<tid>/stat of the main game thread and the render thread every 2 ms
 * (state R running, S sleeping, D waiting for storage). When one is in D it is sent SIGRTMIN+5. Nothing can take
 * a signal during a D wait, so the handler runs the moment the wait ends, on the instruction that waited, with
 * every register: an instruction that touches no memory waited for its own code page; a load or store waited for
 * the address it names (decoded below); the instruction after an svc waited in a system call (x8 = number,
 * x1 = buffer). Each record carries the number of D samples since the last one, so the shares are time.
 *
 * Every 20 s, per thread: the share of time running / waiting for storage / sleeping, MB the thread read from
 * storage and dirtied (/proc/self/task/<tid>/io), the storage waits by what they were for (a page-file area by
 * size@address, the game's code, other game memory, a library, a system call) and the game functions with the
 * most. Plus one process line from /proc/vmstat (swap vs file reads). RT64_WAITSAMP=0 turns it off. */
#define _GNU_SOURCE
#include "core_int.h"
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

int rt64_virt_area(uintptr_t a, uintptr_t *base, size_t *size, const char **name);    /* virt.c */

enum { WT = 4, WR = 1 << 14, WS_PERIOD_NS = 2000000 };
typedef struct {
    _Atomic int tid;
    char who[24];
    int fd;                                   /* /proc/self/task/<tid>/stat, kept open (pread at 0 re-reads it) */
    uintptr_t slo, shi;                       /* native stack, for the frame walk */
    _Atomic int pend;                         /* a signal is on its way */
    int64_t pend_ns;
    _Atomic unsigned dn;                      /* D samples since the last handled signal */
    unsigned st[4], st0[4];                   /* R, S, D, other */
    unsigned long long rd0, wr0; int io0;
} WTgt;
static WTgt g_wt[WT];
static _Atomic int g_nwt;

enum { K_FETCH = 1, K_DATA = 2, K_SYS = 3 };
typedef struct { uint64_t pc, addr, ret[3], gret; uint32_t insn, w; uint16_t nr; uint8_t kind, who, ls; } WSamp;
static WSamp g_ring[WR];
static _Atomic uint32_t g_head;
static uint32_t g_tail;
static int g_sig;

typedef struct { uint64_t x[31], sp, pc; } WRegs;
static int64_t ws_sext(uint64_t v, int bits) { return (int64_t)(v << (64 - bits)) >> (64 - bits); }
/* the address an AArch64 load/store (or DC ZVA) at r->pc touches. Returns 0 if the instruction does not touch
 * memory, 1 for a load, 2 for a store, 3 for both (atomics, compare-and-swap) */
static int ws_ls_addr(uint32_t i, const WRegs *r, uint64_t *out) {
    unsigned rn = (i >> 5) & 31;
    uint64_t base = rn == 31 ? r->sp : r->x[rn];
    if ((i & 0xffffffe0u) == 0xd50b7420u) { unsigned t = i & 31; *out = t == 31 ? 0 : r->x[t]; return 2; }   /* DC ZVA */
    if ((i & 0x0a000000u) != 0x08000000u) return 0;                 /* not a load or store */
    unsigned g = (i >> 28) & 3, v = (i >> 26) & 1, op2 = (i >> 23) & 3, o4 = (i >> 10) & 3, lbit = (i >> 22) & 1;
    if (g == 0) {                                                    /* exclusive/ordered/CAS, or SIMD structures */
        if (v && (i >> 31)) return 0;
        *out = base;
        if (!v && (i & 0x00a00000u) == 0x00a00000u) return 3;       /* CAS / CASP */
        return lbit ? 1 : 2;
    }
    if (g == 1) {
        if (!(op2 & 2)) { *out = r->pc + (uint64_t)(ws_sext((i >> 5) & 0x7ffff, 19) * 4); return 1; }   /* literal */
        if (!((i >> 21) & 1) && o4 == 0) { *out = base + (uint64_t)ws_sext((i >> 12) & 0x1ff, 9); return ((i >> 22) & 3) ? 1 : 2; }  /* LDAPUR/STLUR */
        return 0;
    }
    if (g == 2) {                                                    /* pair */
        unsigned opc = i >> 30; int sc = v ? 2 + (int)opc : 2 + (int)(opc >> 1);
        int64_t off = ws_sext((i >> 15) & 0x7f, 7) * ((int64_t)1 << sc);
        *out = op2 == 1 ? base : base + (uint64_t)off;              /* post-index: the base itself */
        return lbit ? 1 : 2;
    }
    unsigned size = i >> 30, opc = (i >> 22) & 3;                    /* single register */
    int sc = v ? (int)(((opc >> 1) << 2) | size) : (int)size;
    int ld = v ? (int)lbit : opc != 0;
    if (op2 & 2) { *out = base + ((uint64_t)((i >> 10) & 0xfff) << sc); return ld ? 1 : 2; }   /* unsigned offset */
    if (!((i >> 21) & 1)) {                                          /* 9-bit offset: unscaled, post, unprivileged, pre */
        *out = o4 == 1 ? base : base + (uint64_t)ws_sext((i >> 12) & 0x1ff, 9); return ld ? 1 : 2;
    }
    if (o4 == 2) {                                                   /* register offset */
        unsigned rm = (i >> 16) & 31, opt = (i >> 13) & 7, s = (i >> 12) & 1;
        uint64_t m = rm == 31 ? 0 : r->x[rm], e;
        switch (opt) {
        case 2: e = (uint32_t)m; break;
        case 6: e = (uint64_t)(int64_t)(int32_t)m; break;
        case 3: case 7: e = m; break;
        default: return 0;
        }
        *out = base + (e << (s ? sc : 0)); return ld ? 1 : 2;
    }
    if (o4 == 0) { *out = base; return 3; }                          /* atomics (LDADD, SWP, ...) */
    return 0;                                                        /* pointer-authenticated loads */
}

static void ws_record(const WRegs *r, int w, uintptr_t slo, uintptr_t shi) {
    WSamp s; memset(&s, 0, sizeof s);
    s.pc = r->pc; s.who = (uint8_t)w;
    s.w = atomic_exchange_explicit(&g_wt[w].dn, 0, memory_order_relaxed);
    if (!s.w) s.w = 1;
    s.insn = *(const uint32_t *)(uintptr_t)r->pc;
    if ((r->pc & 0xfff) >= 4 && *(const uint32_t *)(uintptr_t)(r->pc - 4) == 0xd4000001u) {
        s.kind = K_SYS; s.nr = (uint16_t)r->x[8]; s.addr = r->x[1];
    } else if ((s.ls = (uint8_t)ws_ls_addr(s.insn, r, &s.addr))) s.kind = K_DATA;
    else s.kind = K_FETCH;
    /* 0.1.138: the game function that called the one waiting (string and copy routines wait for their callers'
     * data): the first return address into the exe on the guest stack */
    RtThread *t = rt64_thread_current();
    if (t) {
        uint64_t sp = t->cpu.r[4], hi = (uint64_t)(uintptr_t)t->stack_hi, lo = rt64_image.base + 0x1000, end = rt64_image.base + rt64_image.size;
        for (uint64_t p = sp & ~7ull; p + 8 <= hi && p < sp + 512; p += 8) {
            uint64_t v = *(const uint64_t *)(uintptr_t)p;
            if (v < lo + 6 || v >= end) continue;
            const uint8_t *c = (const uint8_t *)(uintptr_t)v;
            if (c[-5] != 0xE8 && !(c[-6] == 0xFF && c[-5] == 0x15) && !(c[-2] == 0xFF && (c[-1] & 0xF8) == 0xD0)
                && !(c[-3] == 0xFF && (c[-2] & 0x38) == 0x10)) continue;      /* not after a call */
            s.gret = v; break;
        }
    }
    s.ret[0] = r->x[30];
    uint64_t fp = r->x[29];
    for (int d = 1; d < 3; d++) {
        if (fp < slo || shi < 16 || fp > shi - 16 || (fp & 7)) break;
        const uint64_t *fr = (const uint64_t *)(uintptr_t)fp;
        s.ret[d] = fr[1];
        if (fr[0] <= fp) break;
        fp = fr[0];
    }
    uint32_t h = atomic_fetch_add_explicit(&g_head, 1, memory_order_relaxed);
    g_ring[h & (WR - 1)] = s;
}

static void ws_handler(int sig, siginfo_t *si, void *uc_) {
    (void)sig; (void)si;
    int me = (int)syscall(SYS_gettid), w = -1;
    for (int k = 0; k < WT; k++) if (atomic_load_explicit(&g_wt[k].tid, memory_order_relaxed) == me) { w = k; break; }
    if (w < 0) return;
#if defined(__aarch64__)
    ucontext_t *uc = uc_;
    WRegs r;
    for (int k = 0; k < 31; k++) r.x[k] = uc->uc_mcontext.regs[k];
    r.sp = uc->uc_mcontext.sp; r.pc = uc->uc_mcontext.pc;
    ws_record(&r, w, g_wt[w].slo, g_wt[w].shi);
#elif defined(__x86_64__)                                             /* host tests: the flow only */
    ucontext_t *uc = uc_;
    WRegs r; memset(&r, 0, sizeof r);
    r.pc = (uint64_t)uc->uc_mcontext.gregs[REG_RIP]; r.sp = (uint64_t)uc->uc_mcontext.gregs[REG_RSP];
    r.x[29] = (uint64_t)uc->uc_mcontext.gregs[REG_RBP];
    ws_record(&r, w, g_wt[w].slo, g_wt[w].shi);
#else
    (void)uc_;
#endif
    atomic_store_explicit(&g_wt[w].pend, 0, memory_order_release);
}

static int64_t ws_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec; }
static void *ws_thread(void *arg) {
    (void)arg;
    char b[640]; int pid = getpid();
    struct timespec nx; clock_gettime(CLOCK_MONOTONIC, &nx);
    for (;;) {
        nx.tv_nsec += WS_PERIOD_NS; if (nx.tv_nsec >= 1000000000) { nx.tv_sec++; nx.tv_nsec -= 1000000000; }
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &nx, NULL);
        int64_t t = ws_now();
        if (t - ((int64_t)nx.tv_sec * 1000000000 + nx.tv_nsec) > 100000000) { nx.tv_sec = (time_t)(t / 1000000000); nx.tv_nsec = (long)(t % 1000000000); }
        int n = atomic_load(&g_nwt);
        for (int k = 0; k < n && k < WT; k++) {
            WTgt *w = &g_wt[k];
            if (w->fd < 0) continue;
            ssize_t m = pread(w->fd, b, sizeof b - 1, 0);
            if (m <= 0) { close(w->fd); w->fd = -1; continue; }             /* the thread ended */
            b[m] = 0;
            char *q = strrchr(b, ')');
            if (!q || q[1] != ' ' || !q[2]) continue;
            int idx = q[2] == 'R' ? 0 : q[2] == 'S' ? 1 : q[2] == 'D' ? 2 : 3;
            w->st[idx]++;
            if (idx != 2 || !g_sig) continue;
            atomic_fetch_add_explicit(&w->dn, 1, memory_order_relaxed);
            if (!atomic_load_explicit(&w->pend, memory_order_acquire)) {
                atomic_store(&w->pend, 1); w->pend_ns = t;
                syscall(SYS_tgkill, pid, atomic_load(&w->tid), g_sig);
            } else if (t - w->pend_ns > 300000000) atomic_store(&w->pend, 0);   /* never taken: send again */
        }
    }
    return NULL;
}

static int ws_on(void) { static int v = -1; if (v < 0) { const char *e = getenv("RT64_WAITSAMP"); v = !(e && *e == '0'); } return v; }
/* called by the thread itself (rt64_pin_fast: the main game thread, the render thread) */
void rt64_ws_add(const char *who) {
    if (!ws_on()) return;
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&mu);
    int n = atomic_load(&g_nwt), me = (int)syscall(SYS_gettid);
    if (n >= WT) { pthread_mutex_unlock(&mu); return; }
    for (int k = 0; k < n; k++) if (atomic_load(&g_wt[k].tid) == me) { pthread_mutex_unlock(&mu); return; }
    WTgt *w = &g_wt[n];
    char p[64]; snprintf(p, sizeof p, "/proc/self/task/%d/stat", me);
    w->fd = open(p, O_RDONLY | O_CLOEXEC);
    if (w->fd < 0) { pthread_mutex_unlock(&mu); return; }
    snprintf(w->who, sizeof w->who, "%s", who);
    pthread_attr_t at; void *base = NULL; size_t size = 0;
    if (!pthread_getattr_np(pthread_self(), &at)) { pthread_attr_getstack(&at, &base, &size); pthread_attr_destroy(&at); }
    w->slo = (uintptr_t)base; w->shi = (uintptr_t)base + size; w->io0 = -1;
    if (!g_sig) {
        struct sigaction sa; memset(&sa, 0, sizeof sa);
        sa.sa_sigaction = ws_handler; sa.sa_flags = SA_SIGINFO | SA_RESTART; sigemptyset(&sa.sa_mask);
        if (!sigaction(SIGRTMIN + 5, &sa, NULL)) g_sig = SIGRTMIN + 5;
    }
    atomic_store(&w->tid, me);
    atomic_store(&g_nwt, n + 1);
    if (n == 0) { pthread_t th; if (!pthread_create(&th, NULL, ws_thread, NULL)) pthread_detach(th); }
    pthread_mutex_unlock(&mu);
}

/* ---- the 20 s report ---- */
typedef struct { char key[72]; double w; } WCat;
static int wcat_add(WCat *c, int *nc, int cap, const char *key, double w) {
    for (int i = 0; i < *nc; i++) if (!strcmp(c[i].key, key)) { c[i].w += w; return i; }
    if (*nc < cap) { snprintf(c[*nc].key, sizeof c[0].key, "%s", key); c[*nc].w = w; return (*nc)++; }
    c[cap - 1].w += w;                                               /* the last slot doubles as "the rest" */
    return cap - 1;
}
static int wcat_cmp(const void *a, const void *b) { double x = ((const WCat *)a)->w, y = ((const WCat *)b)->w; return x < y ? 1 : x > y ? -1 : 0; }

typedef struct { uint64_t v; uint32_t i; } WKey;
static int wkey_cmp(const void *a, const void *b) { uint64_t x = ((const WKey *)a)->v, y = ((const WKey *)b)->v; return x < y ? -1 : x > y; }
/* the game function (guest address) each host address is in, or 0: one pass over rt64_funcs for all of them */
static void ws_guest_of(const uint64_t *pcs, size_t n, uint64_t *out) {
    WKey *k = malloc((n ? n : 1) * sizeof *k);
    uint64_t *bh = calloc(n ? n : 1, sizeof *bh), *bv = calloc(n ? n : 1, sizeof *bv);
    if (!k || !bh || !bv) { free(k); free(bh); free(bv); memset(out, 0, n * sizeof *out); return; }
    for (size_t i = 0; i < n; i++) { k[i].v = pcs[i]; k[i].i = (uint32_t)i; }
    qsort(k, n, sizeof *k, wkey_cmp);
    for (size_t f = 0; f < rt64_nfuncs; f++) {
        uint64_t h = (uint64_t)(uintptr_t)rt64_funcs[f].fn;
        size_t lo = 0, hi = n;                                       /* first key >= h */
        while (lo < hi) { size_t m = (lo + hi) / 2; if (k[m].v < h) lo = m + 1; else hi = m; }
        if (lo < n && h > bh[lo]) { bh[lo] = h; bv[lo] = rt64_funcs[f].va; }
    }
    uint64_t mh = 0, mv = 0;
    for (size_t j = 0; j < n; j++) {
        if (bh[j] > mh) { mh = bh[j]; mv = bv[j]; }
        out[k[j].i] = mh && k[j].v - mh < (128u << 10) ? mv : 0;
    }
    free(k); free(bh); free(bv);
}

typedef struct { uint64_t lo, hi; char name[56]; } WMap;
static WMap *g_maps; static int g_nmaps;
static void ws_maps_load(void) {
    free(g_maps); g_maps = NULL; g_nmaps = 0;
    FILE *f = fopen("/proc/self/maps", "r"); if (!f) return;
    int cap = 0; char line[512];
    while (fgets(line, sizeof line, f)) {
        unsigned long long lo, hi; int off = 0;
        if (sscanf(line, "%llx-%llx %*s %*s %*s %*s %n", &lo, &hi, &off) < 2) continue;
        if (g_nmaps == cap) { cap = cap ? cap * 2 : 1024; WMap *m = realloc(g_maps, (size_t)cap * sizeof *m); if (!m) break; g_maps = m; }
        char *nm = off > 0 ? line + off : line + strlen(line);
        size_t l = strlen(nm); while (l && (nm[l - 1] == '\n' || nm[l - 1] == ' ')) nm[--l] = 0;
        const char *b = strrchr(nm, '/'); b = b && nm[0] == '/' ? b + 1 : nm;
        g_maps[g_nmaps].lo = lo; g_maps[g_nmaps].hi = hi;
        snprintf(g_maps[g_nmaps].name, sizeof g_maps[0].name, "%s", *b ? b : "anonymous memory");
        g_nmaps++;
    }
    fclose(f);
}
static const char *ws_map_name(uint64_t a) {
    int lo = 0, hi = g_nmaps;
    while (lo < hi) { int m = (lo + hi) / 2; if (g_maps[m].hi <= a) lo = m + 1; else hi = m; }
    return lo < g_nmaps && g_maps[lo].lo <= a ? g_maps[lo].name : NULL;
}
static const char *ws_lib(uint64_t a) {
    Dl_info di;
    if (!dladdr((void *)(uintptr_t)a, &di) || !di.dli_fname) return NULL;
    const char *b = strrchr(di.dli_fname, '/'); return b ? b + 1 : di.dli_fname;
}
static const char *ws_sysname(unsigned nr) {
    switch (nr) {
    case 17: return "getcwd"; case 29: return "ioctl"; case 48: return "faccessat"; case 56: return "openat"; case 57: return "close";
    case 61: return "getdents64"; case 62: return "lseek"; case 63: return "read"; case 64: return "write"; case 65: return "readv";
    case 67: return "pread64"; case 68: return "pwrite64"; case 73: return "ppoll"; case 78: return "readlinkat"; case 79: return "fstatat";
    case 80: return "fstat"; case 82: return "fsync"; case 83: return "fdatasync"; case 98: return "futex"; case 101: return "nanosleep";
    case 115: return "clock_nanosleep"; case 215: return "munmap"; case 216: return "mremap"; case 222: return "mmap"; case 223: return "fadvise64";
    case 226: return "mprotect"; case 232: return "mincore"; case 233: return "madvise"; case 285: return "copy_file_range";
    default: return NULL;
    }
}
/* what a wait was for, as a short label */
static void ws_what(const WSamp *s, uint64_t gfn, char *o, size_t cap) {
    uintptr_t base = 0; size_t size = 0;
    if (s->kind == K_FETCH) {
        if (gfn) { snprintf(o, cap, "game code"); return; }
        const char *l = ws_lib(s->pc);
        snprintf(o, cap, "code of %s", l ? (strcmp(l, "libmain.so") ? l : "the port") : "?");
        return;
    }
    if (s->kind == K_SYS) {
        const char *n = ws_sysname(s->nr);
        int rd = s->nr == 63 || s->nr == 67 || s->nr == 65;
        const char *hn = NULL;
        int k = rd ? rt64_virt_area((uintptr_t)s->addr, &base, &size, &hn) : 0;
        char nb[16]; if (!n) { snprintf(nb, sizeof nb, "%u", s->nr); n = nb; }
        if (k == 2 && hn) snprintf(o, cap, "system call %s into %s (page file)", n, hn);
        else if (k == 2) snprintf(o, cap, "system call %s into page file %zu@%#lx", n, size >> 20, (unsigned long)base);
        else snprintf(o, cap, "system call %s", n);
        return;
    }
    const char *hn = NULL;
    int k = rt64_virt_area((uintptr_t)s->addr, &base, &size, &hn);
    if (k == 2 && hn) { snprintf(o, cap, "%s (page file)", hn); return; }
    if (k == 2) { snprintf(o, cap, "page file %zu@%#lx", size >> 20, (unsigned long)base); return; }
    if (k == 1 && hn) { snprintf(o, cap, "%s (RAM)", hn); return; }
    if (k == 1) { snprintf(o, cap, "game memory (not page file)"); return; }
    if (s->addr >= rt64_image.base && s->addr < rt64_image.base + rt64_image.size) { snprintf(o, cap, "the exe image"); return; }
    const char *l = ws_lib(s->addr);
    if (l) { snprintf(o, cap, "data of %s", strcmp(l, "libmain.so") ? l : "the port"); return; }
    if (!g_maps) ws_maps_load();
    const char *m = g_maps ? ws_map_name(s->addr) : NULL;
    snprintf(o, cap, "%s", m ? m : "unmapped");
}

static int ws_io(int tid, unsigned long long *rd, unsigned long long *wr) {
    char p[64], b[512]; snprintf(p, sizeof p, "/proc/self/task/%d/io", tid);
    int fd = open(p, O_RDONLY | O_CLOEXEC); if (fd < 0) return 0;
    ssize_t n = read(fd, b, sizeof b - 1); close(fd); if (n <= 0) return 0; b[n] = 0;
    char *r = strstr(b, "\nread_bytes:"), *w = strstr(b, "\nwrite_bytes:");
    if (!r || !w) return 0;
    *rd = strtoull(r + 12, NULL, 10); *wr = strtoull(w + 13, NULL, 10);
    return 1;
}

int rt64_pf_ra_window(void);   /* virt.c */
static int g_ra = -1;           /* how the page file ran in the window being reported (0 read-around, 1 single pages) */
static const char *ws_ra_txt(void) {
    static const char *const t[4] = { "; this window: page file read-around, archives read-ahead", "; this window: page file single pages, archives read-ahead",
                                      "; this window: page file read-around, archives exact reads", "; this window: page file single pages, archives exact reads" };
    return g_ra < 0 ? "" : t[g_ra & 3];
}
static void ws_vmstat(double secs) {
    static const char *const keys[] = { "pgmajfault", "pswpin", "pswpout", "workingset_refault_anon", "workingset_refault_file", "pgpgin", "pgpgout" };
    enum { NK = sizeof keys / sizeof *keys };
    static unsigned long long prev[NK]; static int have = -1;
    unsigned long long cur[NK] = { 0 }; int got = 0;
    FILE *f = fopen("/proc/vmstat", "r");
    if (!f) { if (have == -1) rt64_log("storage: /proc/vmstat is not readable here"); have = -2; return; }
    char line[128];
    while (fgets(line, sizeof line, f))
        for (int k = 0; k < NK; k++) {
            size_t l = strlen(keys[k]);
            if (!strncmp(line, keys[k], l) && line[l] == ' ') { cur[k] = strtoull(line + l + 1, NULL, 10); got |= 1 << k; }
        }
    fclose(f);
    if (have == 1)
        rt64_log("storage (whole system) in %.0f s: %llu page faults read back, %llu pages from swap (%llu to it), %llu anonymous and %llu file pages read again soon after being dropped; %.0f MB read from and %.0f MB written to storage and swap devices%s",
                 secs, cur[0] - prev[0], cur[1] - prev[1], cur[2] - prev[2], cur[3] - prev[3], cur[4] - prev[4],
                 (double)(cur[5] - prev[5]) / 1024.0, (double)(cur[6] - prev[6]) / 1024.0, ws_ra_txt());
    if (have == -1) {
        char sw[600]; sw[0] = 0; FILE *s = fopen("/proc/swaps", "r");
        if (s) { size_t n = fread(sw, 1, sizeof sw - 1, s); fclose(s); sw[n] = 0; for (size_t i = 0; i < n; i++) if (sw[i] == '\n' || sw[i] == '\t') sw[i] = ' '; }
        rt64_log("storage: swap devices: %s", sw[0] ? sw : "(not readable)");
    }
    memcpy(prev, cur, sizeof cur); have = got ? 1 : -2;
}

typedef struct { uint64_t fn, from; uint8_t kind, ci; double w; } WFn;
/* the game function a guest address is in (rt64_funcs is sorted by guest address) */
static uint64_t ws_func_of_va(uint64_t v) {
    if (!rt64_nfuncs || v < rt64_funcs[0].va) return 0;
    size_t lo = 0, hi = rt64_nfuncs;
    while (lo + 1 < hi) { size_t m = (lo + hi) / 2; if (rt64_funcs[m].va <= v) lo = m; else hi = m; }
    return v - rt64_funcs[lo].va < (1u << 20) ? rt64_funcs[lo].va : 0;
}
static int wfn_cmp(const void *a, const void *b) { double x = ((const WFn *)a)->w, y = ((const WFn *)b)->w; return x < y ? 1 : x > y ? -1 : 0; }
void rt64_ws_report(double secs) {
    g_ra = rt64_pf_ra_window();                                  /* 0.1.139: also switches the page file for the next window */
    if (!ws_on()) return;
    ws_vmstat(secs);
    int nt = atomic_load(&g_nwt);
    if (!nt) return;
    uint32_t head = atomic_load_explicit(&g_head, memory_order_acquire), tail = g_tail;
    if (head - tail > WR) tail = head - WR;
    size_t n = head - tail;
    g_tail = head;
    WSamp *s = malloc((n ? n : 1) * sizeof *s);
    uint64_t *pcs = malloc((n ? n : 1) * 4 * sizeof *pcs), *gv = malloc((n ? n : 1) * 4 * sizeof *gv);
    if (!s || !pcs || !gv) { free(s); free(pcs); free(gv); return; }
    for (size_t i = 0; i < n; i++) s[i] = g_ring[(tail + i) & (WR - 1)];
    for (size_t i = 0; i < n; i++) { pcs[4 * i] = s[i].pc; for (int d = 0; d < 3; d++) pcs[4 * i + 1 + d] = s[i].ret[d]; }
    ws_guest_of(pcs, 4 * n, gv);
    free(g_maps); g_maps = NULL; g_nmaps = 0;                        /* loaded again only if needed */
    for (int t = 0; t < nt && t < WT; t++) {
        WTgt *w = &g_wt[t];
        unsigned d[4], tot = 0;
        for (int k = 0; k < 4; k++) { d[k] = w->st[k] - w->st0[k]; w->st0[k] = w->st[k]; tot += d[k]; }
        unsigned long long rd = 0, wr = 0; int io = ws_io(atomic_load(&w->tid), &rd, &wr);
        double mrd = io && w->io0 > 0 ? (double)(rd - w->rd0) / 1048576.0 : -1, mwr = io && w->io0 > 0 ? (double)(wr - w->wr0) / 1048576.0 : -1;
        if (io) { w->rd0 = rd; w->wr0 = wr; w->io0 = 1; }
        if (!tot) continue;
        enum { NC = 24, NF = 2048 };
        WCat cat[NC]; int nc = 0; double wsum = 0, wls[4] = { 0, 0, 0, 0 };
        double cld[NC] = { 0 }, cst[NC] = { 0 };                        /* 0.1.139: per area, data waits and the stores among them */
        WFn *fn = calloc(NF, sizeof *fn);
        /* 0.1.139: the same per area, so the log says which game code touches each heap (ci: category, unsorted) */
        WFn *fa = calloc(NF, sizeof *fa);
        for (size_t i = 0; i < n; i++) {
            if (s[i].who != t) continue;
            uint64_t g0 = gv[4 * i], g = g0;
            for (int k = 1; !g && k < 4; k++) g = gv[4 * i + k];          /* outside game code: the game function behind it */
            char what[72]; ws_what(&s[i], g0, what, sizeof what);
            int ci = wcat_add(cat, &nc, NC, what, s[i].w); wsum += s[i].w;
            if (s[i].kind == K_DATA) { cld[ci] += s[i].w; if (s[i].ls & 2) cst[ci] += s[i].w; }
            if (s[i].kind == K_DATA) wls[s[i].ls & 3] += s[i].w;
            if (fn && g) {
                uint64_t from = s[i].gret ? ws_func_of_va(s[i].gret) : 0;
                if (from == g) from = 0;
                uint64_t key = (g << 2 | s[i].kind) ^ (from * 0x9E3779B97F4A7C15ull);
                size_t h = (size_t)(key * 0x9E3779B97F4A7C15ull >> 40) & (NF - 1);
                for (int p = 0; p < NF; p++, h = (h + 1) & (NF - 1)) {
                    if (fn[h].fn == g && fn[h].kind == s[i].kind && fn[h].from == from) { fn[h].w += s[i].w; break; }
                    if (!fn[h].fn) { fn[h].fn = g; fn[h].kind = s[i].kind; fn[h].from = from; fn[h].w = s[i].w; break; }
                }
                if (fa && s[i].kind == K_DATA) {
                    size_t h2 = (size_t)((key ^ (uint64_t)(ci + 1) * 0xC2B2AE3D27D4EB4Full) * 0x9E3779B97F4A7C15ull >> 40) & (NF - 1);
                    for (int p = 0; p < NF; p++, h2 = (h2 + 1) & (NF - 1)) {
                        if (fa[h2].fn == g && fa[h2].ci == ci && fa[h2].from == from) { fa[h2].w += s[i].w; break; }
                        if (!fa[h2].fn) { fa[h2].fn = g; fa[h2].ci = (uint8_t)ci; fa[h2].kind = K_DATA; fa[h2].from = from; fa[h2].w = s[i].w; break; }
                    }
                }
            }
        }
        WCat catu[NC]; memcpy(catu, cat, sizeof cat[0] * (size_t)nc);   /* unsorted: fa[].ci points here */
        qsort(cat, (size_t)nc, sizeof *cat, wcat_cmp);
        char line[1400]; int o = snprintf(line, sizeof line,
            "waits: %s thread (%d) in %.0f s: running %.1f s, waiting for storage %.1f s, sleeping %.1f s, other %.1f s",
            w->who, atomic_load(&w->tid), secs, secs * d[0] / tot, secs * d[2] / tot, secs * d[1] / tot, secs * d[3] / tot);
        if (mrd >= 0) o += snprintf(line + o, sizeof line - o, "; it read %.0f MB from storage and dirtied %.0f MB", mrd, mwr);
        o += snprintf(line + o, sizeof line - o, "%s", ws_ra_txt());
        if (wsum > 0) {
            o += snprintf(line + o, sizeof line - o, "; storage waits were for:");
            for (int k = 0; k < nc && k < 10 && o < (int)sizeof line - 96; k++) {
                int u = -1; for (int j = 0; j < nc; j++) if (!strcmp(catu[j].key, cat[k].key)) { u = j; break; }
                if (u >= 0 && cld[u] > 0 && cld[u] >= 0.5 * catu[u].w)
                    o += snprintf(line + o, sizeof line - o, " %s %.0f%% (stores %.0f%%);", cat[k].key, 100.0 * cat[k].w / wsum, 100.0 * cst[u] / cld[u]);
                else o += snprintf(line + o, sizeof line - o, " %s %.0f%%;", cat[k].key, 100.0 * cat[k].w / wsum);
            }
            double dl = wls[1] + wls[2] + wls[3];
            if (dl > 0) o += snprintf(line + o, sizeof line - o, " the memory waits were loads %.0f%%, stores %.0f%%, both %.0f%%",
                                      100.0 * wls[1] / dl, 100.0 * wls[2] / dl, 100.0 * wls[3] / dl);
        }
        rt64_log("%s", line);
        if (fn && wsum > 0) {
            size_t m = 0; for (size_t h = 0; h < NF; h++) if (fn[h].fn) fn[m++] = fn[h];
            qsort(fn, m, sizeof *fn, wfn_cmp);
            o = snprintf(line, sizeof line, "waits: %s thread, game functions with the most storage waits (c code, d data, s system call; <- the function that called it):", w->who);
            for (size_t k = 0; k < m && k < 16 && o < (int)sizeof line - 64; k++) {
                o += snprintf(line + o, sizeof line - o, " %llx %c", (unsigned long long)fn[k].fn, "?cds"[fn[k].kind & 3]);
                if (fn[k].from) o += snprintf(line + o, sizeof line - o, "<-%llx", (unsigned long long)fn[k].from);
                o += snprintf(line + o, sizeof line - o, " %.1f%%;", 100.0 * fn[k].w / wsum);
            }
            rt64_log("%s", line);
        }
        if (fa && wsum > 0 && !strcmp(w->who, "main game")) {
            size_t m = 0; for (size_t h = 0; h < NF; h++) if (fa[h].fn) fa[m++] = fa[h];
            qsort(fa, m, sizeof *fa, wfn_cmp);
            o = snprintf(line, sizeof line, "waits: %s thread, by memory area, the game functions that waited on it most (%% of all its storage waits):", w->who);
            int any = 0;
            for (int k = 0; k < nc && k < 5 && o < (int)sizeof line - 160; k++) {
                int u = -1; for (int j = 0; j < nc; j++) if (!strcmp(catu[j].key, cat[k].key)) { u = j; break; }
                if (u < 0) continue;
                int shown = 0;
                for (size_t q = 0; q < m && shown < 5 && o < (int)sizeof line - 64; q++) {
                    if (fa[q].ci != u) continue;
                    if (!shown) o += snprintf(line + o, sizeof line - o, " %s:", cat[k].key);
                    o += snprintf(line + o, sizeof line - o, " %llx", (unsigned long long)fa[q].fn);
                    if (fa[q].from) o += snprintf(line + o, sizeof line - o, "<-%llx", (unsigned long long)fa[q].from);
                    o += snprintf(line + o, sizeof line - o, " %.1f%%,", 100.0 * fa[q].w / wsum);
                    shown++;
                }
                if (shown) { line[o - 1] = ';'; any = 1; }
            }
            if (any) rt64_log("%s", line);
        }
        free(fn); free(fa);
    }
    free(s); free(pcs); free(gv);
}
