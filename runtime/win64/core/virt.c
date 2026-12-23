/* VirtualAlloc / VirtualFree / VirtualProtect / VirtualQuery and GetSystemInfo.
 *
 * Reserved ranges are mapped read/write at once (MAP_NORESERVE: no memory is
 * used until touched), so committing needs no mprotect. That keeps the 4 KB
 * Windows page granularity working on 16 KB-page Android devices. Decommit
 * drops the pages (madvise), so a later commit reads zeros, as on Windows.
 * Protection changes are recorded but not applied: the guest code is lifted C,
 * nothing is executed from guest memory. */
#include "core_int.h"
DWORD k32_ncpu(void);   /* k32_sys.c (weak fallback in core/k32_weak.c) */
#include <sys/mman.h>
#include <sys/statfs.h>
#include <sys/stat.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <time.h>
#include <math.h>
#include <stdatomic.h>
#include <signal.h>
#include <sys/sysinfo.h>
#ifndef FALLOC_FL_KEEP_SIZE
#define FALLOC_FL_KEEP_SIZE  0x01
#endif
#ifndef FALLOC_FL_PUNCH_HOLE
#define FALLOC_FL_PUNCH_HOLE 0x02
#endif

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif
#define MEM_COMMIT   0x1000u
#define MEM_RESERVE  0x2000u
#define MEM_DECOMMIT 0x4000u
#define MEM_RELEASE  0x8000u
#define MEM_FREE     0x10000u
#define MEM_PRIVATE  0x20000u
#define MEM_MAPPED   0x40000u
#define MEM_RESET    0x80000u
#define MEM_TOP_DOWN 0x100000u
#define MEM_LARGE_PAGES 0x20000000u
#define MEM_IMAGE    0x1000000u
#define PAGE_NOACCESS  0x01u
#define PAGE_READWRITE 0x04u
#define ERROR_INVALID_ADDRESS   487u
#define ERROR_INVALID_PARAMETER 87u
#define ERROR_NOT_ENOUGH_MEMORY 8u
#define PG 4096u
#define GRAN 0x10000u

typedef struct {
    uint8_t *base; size_t size;
    uint32_t alloc_protect, type;       /* MEM_PRIVATE or MEM_IMAGE */
    uint8_t *committed;                 /* one byte per 4 KB page (NULL: all committed) */
    uint32_t *protect;                  /* per page (NULL: alloc_protect) */
    int64_t pf_off;                     /* offset in the page file, -1: anonymous memory */
    const char *name;                   /* 0.1.139: the game heap it is, when known (heap_of_caller) */
    int pfm;                            /* 0.1.140: its managed page-file map (g_pfm), -1: none */
} Region;
static Region *g_reg; static int g_nreg, g_capreg;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

static Region *find_locked(const uint8_t *p) {
    for (int i = 0; i < g_nreg; i++) if (p >= g_reg[i].base && p < g_reg[i].base + g_reg[i].size) return &g_reg[i];
    return NULL;
}
static Region *add_locked(uint8_t *base, size_t size, uint32_t prot, uint32_t type, int all_committed) {
    if (g_nreg == g_capreg) {
        int nc = g_capreg ? g_capreg * 2 : 256;
        Region *n = rt64_mmap(nc * sizeof(Region));
        if (g_reg) { memcpy(n, g_reg, g_nreg * sizeof(Region)); rt64_munmap(g_reg, g_capreg * sizeof(Region)); }
        g_reg = n; g_capreg = nc;
    }
    Region *r = &g_reg[g_nreg++];
    memset(r, 0, sizeof *r);
    r->base = base; r->size = size; r->alloc_protect = prot; r->type = type; r->pf_off = -1; r->pfm = -1;
    size_t np = size / PG;
    if (!all_committed) r->committed = rt64_mmap((np + 4095) & ~(size_t)4095);   /* zero = reserved only */
    return r;
}
void rt64_virt_register(void *base, size_t size, uint32_t protect, int image) {
    pthread_mutex_lock(&g_lock);
    add_locked(base, (size + PG - 1) & ~(size_t)(PG - 1), protect, image ? MEM_IMAGE : MEM_PRIVATE, 1);
    pthread_mutex_unlock(&g_lock);
}

static uint8_t *map_range(uint8_t *want, size_t size) {
    if (want) {
        uint8_t *p = mmap(want, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE | MAP_NORESERVE, -1, 0);
        if (p == MAP_FAILED) return NULL;
        if (p != want) { munmap(p, size); return NULL; }
        return p;
    }
    uint8_t *p = mmap(NULL, size + GRAN, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) return NULL;
    uint8_t *a = (uint8_t *)(((uintptr_t)p + GRAN - 1) & ~(uintptr_t)(GRAN - 1));
    if (a > p) munmap(p, (size_t)(a - p));
    size_t tail = (size_t)((p + size + GRAN) - (a + size)); if (tail) munmap(a + size, tail);
    return a;
}

/* ---- Page file ------------------------------------------------------------------------
 * Windows backs committed memory with pagefile.sys, so a 2-4 GB PC writes the game's
 * loading-time pools (FileSystem 680 MB, AssetHeap 828 MB, ...) out to disk and carries
 * on. Android has no disk swap, only zRAM (compressed RAM), and the low-memory killer
 * stops the game once that fills (0.1.24/0.1.25: ~1.3 GB in zRAM at the kill).
 *
 * Here, big reservations (>= RT64_PAGEFILE_MIN_MB, default 64 MB) are mapped MAP_SHARED
 * from one sparse, already-unlinked file in the app's internal storage (RT64_PAGEFILE_DIR,
 * set by main_android). Their pages are then ordinary file pages: once written back to
 * flash the kernel can drop them under pressure and read them back on the next touch,
 * which is what pagefile.sys does. A background thread starts writeback while memory is
 * low, so pages are clean (instantly droppable) before the killer looks.
 *   - Fresh pages read as zero (sparse file); decommit/reset/release punch holes, so the
 *     space is given back and a later commit reads zeros, as on Windows.
 *   - The file is unlinked at once: it disappears when the process ends, even if killed.
 *   - Size: RT64_PAGEFILE_MB (port_settings.c): reservations are backed until their total
 *     would pass it, so the file never grows beyond it; capped at free space minus 1 GB.
 *   - Off with RT64_PAGEFILE=0. Where hole punching is missing (SD card through FUSE),
 *     freed memory is zero-filled instead. */
void rt64_log_guest_stack(const char *why);   /* threads.c */
static int g_pf_fd = -2;              /* -2 not tried yet, -1 off */
static int64_t g_pf_next;             /* bump allocator of file offsets (64 KB units) */
static size_t g_pf_min = 16u << 20;     /* 0.1.40: 16 MB (was 64): more of the game's pools leave zRAM */
static size_t g_pf_mapped;            /* bytes of reservations backed by the file */
static int g_pf_rand;                 /* page-file mappings are MADV_RANDOM (0.1.139 test, 0.1.140 always; rt64_pf_ra_window) */
/* 0.1.121: the page file's size on storage (allocated blocks; the file is sparse and freed ranges are punched
 * out), for the FPS counter's RAMb. 0 when there is no page file. */
int64_t rt64_pagefile_disk_bytes(void) {
    int fd = g_pf_fd; struct stat st;
    if (fd < 0) return 0;
    if (fstat(fd, &st)) return -1;
    return (int64_t)st.st_blocks * 512;
}
static size_t g_pf_limit;             /* the most disk space the file may use (RT64_PAGEFILE_MB) */
static size_t g_pf_room;              /* the most reserved space it may back: free storage - 1 GB */
static int g_pf_punch = 1;            /* hole punching works (else decommit writes zeros) */

static int64_t meminfo_kb(const char *key) {
    FILE *f = fopen("/proc/meminfo", "r");
    if (!f) return -1;
    char line[128]; int64_t v = -1; size_t kl = strlen(key);
    while (fgets(line, sizeof line, f)) if (!strncmp(line, key, kl) && line[kl] == ':') { v = atoll(line + kl + 1); break; }
    fclose(f);
    return v;
}
/* 0.1.138: the writeback below ran every second whenever less than 1200 MB was available, i.e. all through play
 * (670-970 MB). TJ's 0.1.137 log (5064b586): 0.9-1.5 GB written to storage every 20 s while only ~7 MB was dirty,
 * and the main thread waited 9.5-11.6 s of every 20 s for storage. Pages the game keeps writing (its heaps, per-frame
 * data) were written out again every second, competing with the reads it waits for, and the next store to each such
 * page waits for that write to finish. Android's own writeback already writes a dirty page within a few seconds, so
 * this now runs only when memory is really short: below RT64_PF_FLUSH_MB (500) available, at most every 5 s. */
static long pf_sysctl(const char *name) {
    char p[96]; snprintf(p, sizeof p, "/proc/sys/vm/%s", name);
    FILE *f = fopen(p, "r"); long v = -1; if (!f) return -1;
    if (fscanf(f, "%ld", &v) != 1) v = -1;
    fclose(f); return v;
}
static void *pf_flusher(void *arg) {
    (void)arg;
    int64_t last_dirty = -1;
    const char *fe = getenv("RT64_PF_FLUSH_MB");
    int64_t flush_kb = (int64_t)(fe && atoi(fe) > 0 ? atoi(fe) : 500) << 10;
    rt64_log("pagefile: writeback forced only below %lld MB available (at most every 5 s); Android writes dirty pages after %ld cs, checking every %ld cs (-1: not readable)",
             (long long)(flush_kb >> 10), pf_sysctl("dirty_expire_centisecs"), pf_sysctl("dirty_writeback_centisecs"));
    struct timespec last_flush = { 0, 0 };
    for (;;) {
        struct timespec ts = { 1, 0 }; nanosleep(&ts, NULL);
        int64_t avail = meminfo_kb("MemAvailable");
        if (avail < 0 || avail > flush_kb) continue;              /* let the kernel decide */
        struct timespec tn; clock_gettime(CLOCK_MONOTONIC, &tn);
        if (last_flush.tv_sec && tn.tv_sec - last_flush.tv_sec < 5) continue;
        last_flush = tn;
        /* start writeback of every dirty page (async; returns at once). Clean file pages are
         * the first thing reclaim drops, before Android's killer acts. */
        sync_file_range(g_pf_fd, 0, 0, SYNC_FILE_RANGE_WRITE);
        int64_t dirty = meminfo_kb("Dirty");
        if (dirty >= 0 && (last_dirty < 0 || llabs(dirty - last_dirty) > (64 << 10)))
            rt64_log("pagefile: memory low (%lld MB available), writing back; %lld MB dirty system-wide, %zu MB reserved in the page file",
                     (long long)(avail >> 10), (long long)(dirty >> 10), g_pf_mapped >> 20);
        last_dirty = dirty;
        /* 0.1.40: close to Android's low-memory killer (~526 MB on a 3.6 GB phone), push the page-file
         * pages out ourselves: below 800 MB mark them cold (reclaim takes them first), below 600 MB
         * page them out now (written back and freed; they are read back from flash on the next
         * touch). The GPU's memory cannot be swapped, so this is where RAM can be won back before
         * the killer picks the game. */
        /* 0.1.41: much gentler. 0.1.40 paged every page-file region out every second below 600 MB,
         * i.e. the game's working set too; it then read it straight back from flash (1-3 fps, the
         * world never finished loading). Now: mark cold every 5 s below 650 MB; page out at most
         * every 20 s, only below 420 MB (the game survived at ~380 MB in 0.1.40). */
        /* 0.1.60: no more blanket MADV_COLD. Marking all 7.6 GB of page-file memory cold every 5 s
         * (free memory sits at 400-500 MB in the open world) made reclaim evict the game's hot
         * working set first, which it then read straight back from flash: seconds per frame with
         * the CPU and GPU idle (log d1898fa8). Clean page-file pages already count as available
         * memory and the kernel reclaims them least-recently-used first. Page-out is kept only as an
         * emergency step, below 300 MB and at most once a minute. */
        static time_t last_out;
        time_t tnow = time(NULL);
        int want_out = avail < (300 << 10) && tnow - last_out >= 60;
        if (want_out) {
            int advice = 21 /* MADV_PAGEOUT */;
            last_out = tnow;
            size_t done = 0;
            struct { uint8_t *b; size_t n; } snap[256]; int ns = 0;
            pthread_mutex_lock(&g_lock);                 /* copy the list; advise without the lock */
            for (int i = 0; i < g_nreg && ns < 256; i++)
                if (g_reg[i].pf_off >= 0) { snap[ns].b = g_reg[i].base; snap[ns].n = g_reg[i].size; ns++; }
            pthread_mutex_unlock(&g_lock);
            for (int i = 0; i < ns; i++) if (!madvise(snap[i].b, snap[i].n, advice)) done += snap[i].n;
            static time_t last_said;
            time_t now = time(NULL);
            if (now - last_said >= 30) {
                last_said = now;
                rt64_log("pagefile: memory very low (%lld MB available): %s %zu MB of page-file memory",
                         (long long)(avail >> 10), advice == 21 ? "paged out" : "marked cold", done >> 20);
            }
        }
    }
    return NULL;
}
/* ---- 0.1.140: the page file managed by the port ------------------------------------------------------------
 * TJ (2026-12-23): "only write to the page file when ram is full". To the kernel a MAP_SHARED page file is an
 * ordinary file: every page the game changes is written back on the kernel's timer (dirty_expire_centisecs, 30 s
 * by default, which Android keeps) and all of them at once when memory runs short, full RAM or not. TJ's
 * 0.1.137/0.1.138 logs: 0.7-1.5 GB written every 20 s.
 * Now each page-file reservation is mapped MAP_PRIVATE from the file in 1 MB chunks, each its own mapping (the
 * file offsets leave a 64 KB gap between chunks, so the kernel cannot merge them). A page the game changes is then
 * the process's own memory (RAM, zRAM when cold), which the kernel never writes to the file; pages never changed
 * read from the file (holes read as zeros). The port writes chunks out itself, and only while free RAM
 * (MemAvailable, less whatever the phone has beyond the memory budget, RT64_RAM_MB) is under RT64_PF_LOW_MB (600):
 * the chunk written least recently is write-protected, copied into the file (pwrite; zero pages are skipped) and
 * its private pages dropped, so the game reads it back from the file cache, or from storage once the kernel has
 * reclaimed that cache (the kernel's own file LRU decides that, by reads).
 * Chunk state, one atomic word per chunk: pins (kernel reads in progress into it, low 16 bits), DIRTY (changed
 * since it was last written out or emptied), RO (write-protected: clean, or aged to see whether it is still
 * written), LOCK (a change with mprotect in progress), FILE (the file holds data for it), DEAD (released).
 *  - A write to a write-protected chunk faults (SIGSEGV, SEGV_ACCERR). rt64_pf_fault(), which the crash handler
 *    calls first, makes the chunk writable, marks it DIRTY with the time, and the write is retried.
 *  - The kernel cannot take that fault for us, so reads by system call into this memory (ReadFile, lowlod,
 *    random bytes, pad reports) pin their range first (rt64_pf_pin / rt64_pf_unpin): writable, never written out
 *    meanwhile. A read that fills whole pages of a chunk the file holds data for punches that part of the file
 *    first, so the kernel does not read the old contents back from storage only to have them overwritten.
 *  - While free RAM is short, chunks not written for 2 s are write-protected again (aging), so the next write
 *    shows they are still in use; chunks written out are those aged and not written since, oldest first.
 * RT64_PF_MANAGED=0: the shared mapping of 0.1.139 and before. */
#define PFC     (1u << 20)
#define PFC_GAP GRAN
#define CS_PINS  0xFFFFu
#define CS_DIRTY (1u << 16)
#define CS_RO    (1u << 17)
#define CS_LOCK  (1u << 18)
#define CS_FILE  (1u << 19)
#define CS_DEAD  (1u << 20)
typedef struct { uint8_t *b; size_t size; int64_t foff; uint32_t nch; _Atomic int live; _Atomic uint32_t *cst; _Atomic uint32_t *lastw; int first; } PfMap;
/* first: the game's FileSystem heap (compressed archive data, which zRAM cannot shrink): its chunks go to the
 * file before others that were written as long ago (rt64_pf_write_first). */
#define PFM_MAX 1024
static PfMap g_pfm[PFM_MAX]; static _Atomic int g_npfm;
static int g_pf_managed = -1;
static _Atomic uint32_t g_pf_tick = 1;          /* seconds, advanced by the manager thread */
static _Atomic unsigned long long g_pfm_out, g_pfm_outn, g_pfm_faults, g_pfm_aged, g_pfm_pins, g_pfm_punched;
static int pfm_on(void) {
    if (g_pf_managed < 0) { const char *e = getenv("RT64_PF_MANAGED"); g_pf_managed = !(e && *e == '0'); }
    return g_pf_managed;
}
static PfMap *pfm_find(const uint8_t *a, uint32_t *ci) {
    int n = atomic_load_explicit(&g_npfm, memory_order_acquire);
    for (int k = 0; k < n; k++) {
        PfMap *m = &g_pfm[k];
        if (atomic_load_explicit(&m->live, memory_order_acquire) && a >= m->b && a < m->b + m->size) { *ci = (uint32_t)((size_t)(a - m->b) / PFC); return m; }
    }
    return NULL;
}
/* the lowest managed map starting in (a, e), or NULL */
static PfMap *pfm_next(const uint8_t *a, const uint8_t *e) {
    int n = atomic_load_explicit(&g_npfm, memory_order_acquire); PfMap *best = NULL;
    for (int k = 0; k < n; k++) {
        PfMap *m = &g_pfm[k];
        if (atomic_load_explicit(&m->live, memory_order_acquire) && m->b > a && m->b < e && (!best || m->b < best->b)) best = m;
    }
    return best;
}
static inline uint8_t *pfc_base(const PfMap *m, uint32_t i) { return m->b + (size_t)i * PFC; }
static inline size_t pfc_len(const PfMap *m, uint32_t i) { size_t o = (size_t)i * PFC; return m->size - o < PFC ? m->size - o : PFC; }
static inline int64_t pfc_off(const PfMap *m, uint32_t i) { return m->foff + (int64_t)i * (PFC + PFC_GAP); }
static uint32_t pfc_lock(_Atomic uint32_t *c) {             /* returns the state, LOCK not included */
    for (unsigned spin = 0;; spin++) {
        uint32_t v = atomic_load_explicit(c, memory_order_relaxed);
        if (!(v & CS_LOCK) && atomic_compare_exchange_weak_explicit(c, &v, v | CS_LOCK, memory_order_acquire, memory_order_relaxed)) return v;
        if (spin > 100) { struct timespec d = { 0, 20000 }; nanosleep(&d, NULL); }
    }
}
/* set bits, then clear bits and LOCK (pins may have dropped meanwhile: unpinning takes no lock) */
static void pfc_unlock(_Atomic uint32_t *c, uint32_t set, uint32_t clr) {
    if (set) atomic_fetch_or_explicit(c, set, memory_order_relaxed);
    atomic_fetch_and_explicit(c, ~(clr | CS_LOCK), memory_order_release);
}
/* write-protected -> writable and DIRTY (state given without LOCK; the chunk is locked) */
static int pfc_open_locked(PfMap *m, uint32_t i, uint32_t v) {
    if (!(v & CS_RO)) return 1;
    if (mprotect(pfc_base(m, i), pfc_len(m, i), PROT_READ | PROT_WRITE)) return 0;
    atomic_store_explicit(&m->lastw[i], atomic_load_explicit(&g_pf_tick, memory_order_relaxed), memory_order_relaxed);
    return 1;
}
/* SIGSEGV with SEGV_ACCERR (crash handler, main_android.c): 1 = a managed chunk was opened, retry the write */
int rt64_pf_fault(void *addr) {
    static __thread void *t_last; static __thread unsigned t_rep;
    uint32_t i; PfMap *m = pfm_find((const uint8_t *)addr, &i);
    if (!m) return 0;
    if (addr == t_last) { if (++t_rep > 1000) return 0; } else { t_last = addr; t_rep = 0; }   /* never loop forever */
    _Atomic uint32_t *c = &m->cst[i];
    uint32_t v = pfc_lock(c);
    if (v & CS_DEAD) { pfc_unlock(c, 0, 0); return 0; }
    if (!pfc_open_locked(m, i, v)) { pfc_unlock(c, 0, 0); return 0; }
    pfc_unlock(c, (v & CS_RO) ? CS_DIRTY : 0, CS_RO);
    atomic_fetch_add_explicit(&g_pfm_faults, 1, memory_order_relaxed);
    return 1;
}
/* calls f(m, i, lo, hi) for every managed chunk part in [p, p+n) */
typedef void (*PfcFn)(PfMap *m, uint32_t i, uint8_t *lo, uint8_t *hi, void *ctx);
static int pfm_each(void *p, size_t n, PfcFn f, void *ctx) {
    if (!n || g_pf_managed != 1) return 0;
    uint8_t *a = p, *e = a + n; int any = 0;
    while (a < e) {
        uint32_t i; PfMap *m = pfm_find(a, &i);
        if (!m) { m = pfm_next(a, e); if (!m) break; a = m->b; continue; }
        uint8_t *me = m->b + m->size;
        for (; a < e && a < me; i++) {
            uint8_t *cb = pfc_base(m, i), *ce = cb + pfc_len(m, i);
            uint8_t *lo = a, *hi = e < ce ? e : ce;
            f(m, i, lo, hi, ctx); any = 1;
            a = ce;
        }
    }
    return any;
}
static void pin_one(PfMap *m, uint32_t i, uint8_t *lo, uint8_t *hi, void *ctx) {
    int overwrite = *(int *)ctx;
    _Atomic uint32_t *c = &m->cst[i];
    uint32_t v = pfc_lock(c);
    if (v & CS_DEAD) { pfc_unlock(c, 0, 0); return; }
    if ((v & CS_PINS) == CS_PINS || !pfc_open_locked(m, i, v)) { pfc_unlock(c, 0, 0); return; }   /* cannot happen */
    if (overwrite && (v & CS_FILE)) {          /* whole pages about to be overwritten: no old contents from storage */
        uint8_t *a = (uint8_t *)(((uintptr_t)lo + PG - 1) & ~(uintptr_t)(PG - 1)), *b = (uint8_t *)((uintptr_t)hi & ~(uintptr_t)(PG - 1));
        if (b > a && !fallocate(g_pf_fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, pfc_off(m, i) + (a - pfc_base(m, i)), (off_t)(b - a)))
            atomic_fetch_add_explicit(&g_pfm_punched, (unsigned long long)(b - a), memory_order_relaxed);
    }
    atomic_fetch_add_explicit(c, 1, memory_order_relaxed);
    pfc_unlock(c, (v & CS_RO) ? CS_DIRTY : 0, CS_RO);
}
static void unpin_one(PfMap *m, uint32_t i, uint8_t *lo, uint8_t *hi, void *ctx) {
    (void)lo; (void)hi; (void)ctx;
    _Atomic uint32_t *c = &m->cst[i];
    uint32_t v = atomic_load_explicit(c, memory_order_relaxed);
    while (v & CS_PINS) if (atomic_compare_exchange_weak_explicit(c, &v, v - 1, memory_order_release, memory_order_relaxed)) break;
}
/* Before a system call writes into [p, p+n): returns 1 if it is managed page-file memory (then call rt64_pf_unpin
 * with the same range afterwards). overwrite: the call fills the range completely. */
int rt64_pf_pin(void *p, size_t n, int overwrite) {
    if (g_pf_managed != 1) return 0;
    int any = pfm_each(p, n, pin_one, &overwrite);
    if (any) atomic_fetch_add_explicit(&g_pfm_pins, 1, memory_order_relaxed);
    return any;
}
void rt64_pf_unpin(void *p, size_t n) { if (g_pf_managed == 1) pfm_each(p, n, unpin_one, NULL); }

static int page_zero(const uint8_t *p) {
    const uint64_t *q = (const uint64_t *)p; uint64_t acc = 0;
    for (unsigned k = 0; k < PG / 8; k += 8) { acc |= q[k] | q[k + 1] | q[k + 2] | q[k + 3] | q[k + 4] | q[k + 5] | q[k + 6] | q[k + 7]; if (acc) return 0; }
    return 1;
}
/* Write chunk i out (it is DIRTY, unpinned, not locked; v its state). 1 done, 0 skipped, -1 the file refused. */
static int pfc_evict(PfMap *m, uint32_t i) {
    _Atomic uint32_t *c = &m->cst[i];
    uint32_t v = atomic_load_explicit(c, memory_order_relaxed);
    if ((v & (CS_LOCK | CS_DEAD | CS_PINS)) || !(v & CS_DIRTY)) return 0;
    if (!atomic_compare_exchange_strong_explicit(c, &v, v | CS_LOCK, memory_order_acquire, memory_order_relaxed)) return 0;
    uint8_t *b = pfc_base(m, i); size_t len = pfc_len(m, i); int64_t off = pfc_off(m, i);
    if (!(v & CS_RO) && mprotect(b, len, PROT_READ)) { pfc_unlock(c, 0, 0); return 0; }
    size_t p = 0, wrote = 0; int bad = 0;
    while (p < len && !bad) {                     /* runs of zero / non-zero pages */
        int z = page_zero(b + p); size_t q = p + PG;
        while (q < len && page_zero(b + q) == z) q += PG;
        if (!z) {
            size_t w = p;
            while (w < q) {
                ssize_t k = pwrite(g_pf_fd, b + w, q - w, (off_t)(off + (int64_t)w));
                if (k < 0 && errno == EINTR) continue;
                if (k <= 0) { bad = 1; break; }
                w += (size_t)k;
            }
            wrote += w - p;
        } else if ((v & CS_FILE) && fallocate(g_pf_fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)(off + (int64_t)p), (off_t)(q - p))) bad = 1;
        p = q;
    }
    if (bad) {                                    /* keep it as it is (in memory, changed) */
        if (!(v & CS_RO)) mprotect(b, len, PROT_READ | PROT_WRITE);
        pfc_unlock(c, 0, 0);
        return -1;
    }
    madvise(b, len, MADV_DONTNEED);               /* private copies gone: reads come from the file again */
    pfc_unlock(c, CS_RO | (wrote ? CS_FILE : 0), CS_DIRTY);
    atomic_fetch_add_explicit(&g_pfm_out, wrote, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_pfm_outn, 1, memory_order_relaxed);
    return 1;
}
/* Map [p, p+sz) (reserved anonymously) privately from the file at off, in chunks, all write-protected and clean.
 * Returns the map index or -1 (then nothing changed). */
static int pfm_back_locked(uint8_t *p, size_t sz, int64_t off) {
    int slot = atomic_load_explicit(&g_npfm, memory_order_relaxed);
    if (slot >= PFM_MAX) return -1;
    uint32_t nch = (uint32_t)((sz + PFC - 1) / PFC);
    size_t cb = ((size_t)nch * 4 + 4095) & ~(size_t)4095;
    _Atomic uint32_t *cst = rt64_mmap(cb), *lastw = rt64_mmap(cb);
    if (!cst || !lastw) { if (cst) rt64_munmap((void *)cst, cb); if (lastw) rt64_munmap((void *)lastw, cb); return -1; }
    PfMap *m = &g_pfm[slot];
    m->b = p; m->size = sz; m->foff = off; m->nch = nch; m->cst = cst; m->lastw = lastw; m->first = 0;
    for (uint32_t i = 0; i < nch; i++) {
        void *q = mmap(pfc_base(m, i), pfc_len(m, i), PROT_READ, MAP_PRIVATE | MAP_FIXED | MAP_NORESERVE, g_pf_fd, (off_t)pfc_off(m, i));
        if (q == MAP_FAILED) {
            mmap(p, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
            rt64_munmap((void *)cst, cb); rt64_munmap((void *)lastw, cb);
            return -1;
        }
        atomic_store_explicit(&cst[i], CS_RO, memory_order_relaxed);
    }
    atomic_store_explicit(&m->live, 1, memory_order_release);
    atomic_store_explicit(&g_npfm, slot + 1, memory_order_release);
    return slot;
}
static void drop_one(PfMap *m, uint32_t i, uint8_t *lo, uint8_t *hi, void *ctx) {
    (void)ctx;
    lo = (uint8_t *)(((uintptr_t)lo + PG - 1) & ~(uintptr_t)(PG - 1)); hi = (uint8_t *)((uintptr_t)hi & ~(uintptr_t)(PG - 1));
    if (hi <= lo) return;
    _Atomic uint32_t *c = &m->cst[i];
    uint32_t v = pfc_lock(c);                     /* waits for a write-out of this chunk to finish */
    if (v & CS_DEAD) { pfc_unlock(c, 0, 0); return; }
    uint8_t *cb = pfc_base(m, i); size_t len = pfc_len(m, i);
    if (v & CS_FILE) fallocate(g_pf_fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, pfc_off(m, i) + (lo - cb), (off_t)(hi - lo));
    madvise(lo, (size_t)(hi - lo), MADV_DONTNEED);
    if (lo == cb && hi == cb + len && !(v & CS_PINS)) {   /* the whole chunk: clean and empty again */
        if (!(v & CS_RO)) mprotect(cb, len, PROT_READ);
        pfc_unlock(c, CS_RO, CS_DIRTY | CS_FILE);
    } else pfc_unlock(c, 0, 0);
}
/* MEM_RELEASE: every chunk dead (and left locked), the file space given back. The caller unmaps. */
static void pfm_release_locked(int k) {
    PfMap *m = &g_pfm[k];
    for (uint32_t i = 0; i < m->nch; i++) { uint32_t v = pfc_lock(&m->cst[i]); (void)v; atomic_fetch_or_explicit(&m->cst[i], CS_DEAD, memory_order_release); }
    atomic_store_explicit(&m->live, 0, memory_order_release);
    fallocate(g_pf_fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, m->foff, (off_t)m->nch * (PFC + PFC_GAP));
    /* m->cst / m->lastw are kept: a stale lookup elsewhere still reads valid memory */
}
typedef struct { int64_t lastw; uint16_t k; uint32_t i; } PfCand;
static int cand_cmp(const void *a, const void *b) { const PfCand *x = a, *y = b; return x->lastw < y->lastw ? -1 : x->lastw > y->lastw; }
static uint64_t ram_plan_bytes(void) {
    uint64_t rt64_ram_plan(void) __attribute__((weak));
    return rt64_ram_plan ? rt64_ram_plan() : 0;
}
static void *pf_manager(void *arg) {
    (void)arg;
    const char *le = getenv("RT64_PF_LOW_MB");
    int64_t low = (int64_t)(le && atoi(le) > 0 ? atoi(le) : 600) << 20;
    struct sysinfo si; uint64_t real = sysinfo(&si) == 0 ? (uint64_t)si.totalram * si.mem_unit : 0, plan = ram_plan_bytes();
    int64_t extra = plan && real > plan ? (int64_t)(real - plan) : 0;      /* RAM the phone has beyond the plan */
    rt64_log("pagefile: managed by the port: changed memory stays in RAM (zRAM when cold) and is written to the page file only while free RAM is under %lld MB%s%s; Android's own writeback (dirty pages after %ld cs) no longer applies to it",
             (long long)(low >> 20), extra ? ", counting this phone's RAM beyond the Memory budget as used" : "", extra ? "" : "", pf_sysctl("dirty_expire_centisecs"));
    PfCand *cand = NULL; size_t ncap = 0;
    unsigned round = 0;
    for (;;) {
        struct timespec ts = { 0, 250000000 }; nanosleep(&ts, NULL);
        if (++round % 4 == 0) atomic_fetch_add_explicit(&g_pf_tick, 1, memory_order_relaxed);
        if (round % 16 == 0) { void rt64_crash_handler_check(void) __attribute__((weak)); if (rt64_crash_handler_check) rt64_crash_handler_check(); }
        uint32_t now = atomic_load_explicit(&g_pf_tick, memory_order_relaxed);
        int64_t avail = meminfo_kb("MemAvailable");
        if (avail < 0) continue;
        int64_t eff = (avail << 10) - extra;
        if (eff >= low + (256ll << 20)) continue;                          /* plenty: nothing to do, nothing written */
        int nm = atomic_load_explicit(&g_npfm, memory_order_acquire);
        /* aging, every 4 s while close to the line: chunks whose last caught write is 4 s old are write-protected again,
         * so the next write to them is seen (each write-hot chunk costs one caught write per 4 s, about 15 us) */
        if (round % 16 == 0) {
            for (int k = 0; k < nm; k++) {
                PfMap *m = &g_pfm[k]; if (!atomic_load_explicit(&m->live, memory_order_acquire)) continue;
                for (uint32_t i = 0; i < m->nch; i++) {
                    _Atomic uint32_t *c = &m->cst[i];
                    uint32_t v = atomic_load_explicit(c, memory_order_relaxed);
                    if ((v & (CS_RO | CS_LOCK | CS_DEAD | CS_PINS)) || !(v & CS_DIRTY)) continue;
                    if (now - atomic_load_explicit(&m->lastw[i], memory_order_relaxed) < 4) continue;
                    if (!atomic_compare_exchange_strong_explicit(c, &v, v | CS_LOCK, memory_order_acquire, memory_order_relaxed)) continue;
                    if (!mprotect(pfc_base(m, i), pfc_len(m, i), PROT_READ)) { pfc_unlock(c, CS_RO, 0); atomic_fetch_add_explicit(&g_pfm_aged, 1, memory_order_relaxed); }
                    else pfc_unlock(c, 0, 0);
                }
            }
        }
        if (eff >= low) continue;
        /* RAM is full: write out the chunks aged and not written since, least recently written first */
        size_t nc = 0;
        for (int k = 0; k < nm; k++) {
            PfMap *m = &g_pfm[k]; if (!atomic_load_explicit(&m->live, memory_order_acquire)) continue;
            for (uint32_t i = 0; i < m->nch; i++) {
                uint32_t v = atomic_load_explicit(&m->cst[i], memory_order_relaxed);
                if ((v & (CS_LOCK | CS_DEAD | CS_PINS)) || (v & (CS_DIRTY | CS_RO)) != (CS_DIRTY | CS_RO)) continue;
                if (nc == ncap) { size_t nn = ncap ? ncap * 2 : 4096; PfCand *t = realloc(cand, nn * sizeof *t); if (!t) break; cand = t; ncap = nn; }
                cand[nc].lastw = (int64_t)atomic_load_explicit(&m->lastw[i], memory_order_relaxed) - (m->first ? 30 : 0);   /* ticks are seconds */
                cand[nc].k = (uint16_t)k; cand[nc].i = i; nc++;
            }
        }
        if (!nc) continue;
        qsort(cand, nc, sizeof *cand, cand_cmp);
        int64_t need = low + (128ll << 20) - eff;
        int64_t cap = eff < low - (128ll << 20) ? 48ll << 20 : 16ll << 20;  /* 64 MB/s, 192 MB/s when far under the line */
        if (need > cap) need = cap;
        for (size_t j = 0; j < nc && need > 0; j++) {
            int r = pfc_evict(&g_pfm[cand[j].k], cand[j].i);
            if (r < 0) { rt64_log("pagefile: writing memory out failed (errno %d)", errno); break; }
            if (r > 0) need -= PFC;
        }
    }
    return NULL;
}
/* one line for the 20 s report (rt64_pf_report) */
static void pfm_report(double secs) {
    static unsigned long long l_out, l_n, l_f, l_a, l_p, l_pu;
    unsigned long long o = atomic_load(&g_pfm_out), n = atomic_load(&g_pfm_outn), f = atomic_load(&g_pfm_faults),
                       a = atomic_load(&g_pfm_aged), p = atomic_load(&g_pfm_pins), pu = atomic_load(&g_pfm_punched);
    size_t dirty = 0, file = 0, total = 0;
    int nm = atomic_load_explicit(&g_npfm, memory_order_acquire);
    for (int k = 0; k < nm; k++) {
        PfMap *m = &g_pfm[k]; if (!atomic_load_explicit(&m->live, memory_order_acquire)) continue;
        for (uint32_t i = 0; i < m->nch; i++) { uint32_t v = atomic_load_explicit(&m->cst[i], memory_order_relaxed); total++; if (v & CS_DIRTY) dirty++; if (v & CS_FILE) file++; }
    }
    rt64_log("pagefile (managed) in %.0f s: %.0f MB written out (%llu chunks), %.1f MB/s; %zu of %zu chunks (1 MB) changed and in memory, %zu with data in the file; %llu first writes caught, %llu aged, %llu system-call reads pinned, %.0f MB punched before reads",
             secs, (o - l_out) / 1048576.0, n - l_n, (o - l_out) / 1048576.0 / secs, dirty, total, file, f - l_f, a - l_a, p - l_p, (pu - l_pu) / 1048576.0);
    l_out = o; l_n = n; l_f = f; l_a = a; l_p = p; l_pu = pu;
}

static int pf_ra_mode(void);
static void pf_init_locked(void) {
    g_pf_fd = -1;
    (void)pf_ra_mode();               /* page file single pages and exact archive reads unless RT64_PF_RA says otherwise */
    const char *on = getenv("RT64_PAGEFILE");
    const char *dir = getenv("RT64_PAGEFILE_DIR");
    if ((on && *on == '0') || !dir || !*dir) { if (dir) rt64_log("pagefile: off"); return; }
    const char *mn = getenv("RT64_PAGEFILE_MIN_MB");
    if (mn && atoi(mn) > 0) g_pf_min = (size_t)atoi(mn) << 20;
    struct statfs sf;
    uint64_t freeb = statfs(dir, &sf) == 0 ? (uint64_t)sf.f_bavail * sf.f_bsize : 0;
    /* Size (RT64_PAGEFILE_MB) = the most disk space the file may use. 0.1.40: it used to cap the
     * total *reserved*, and the game reserves far more than it touches (4 GB reserved within 6 s), so
     * later pools (two 1 GB ones, 183, 128, 80 MB) stayed in RAM and went to zRAM. Now any reservation
     * is backed while the file's real (sparse) size is under the setting and the reserved total fits
     * in the free storage minus 1 GB, which the game can never fill. */
    const char *lim = getenv("RT64_PAGEFILE_MB");
    uint64_t want = (uint64_t)(lim && atoll(lim) > 0 ? atoll(lim) : 4096) << 20;
    uint64_t room = freeb > (1ull << 30) ? freeb - (1ull << 30) : 0;
    if (want > room) {
        rt64_log("pagefile: %llu MB asked for, but only %llu MB free in %s; using %llu MB",
                 (unsigned long long)(want >> 20), (unsigned long long)(freeb >> 20), dir, (unsigned long long)(room >> 20));
        want = room;
    }
    if (want < g_pf_min) { rt64_log("pagefile: not enough free space in %s; not used", dir); return; }
    g_pf_limit = (size_t)want;
    g_pf_room = (size_t)room;
    char path[1200]; snprintf(path, sizeof path, "%s/pagefile.%d", dir, (int)getpid());
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) { rt64_log("pagefile: cannot create %s (errno %d)", path, errno); return; }
    unlink(path);
    /* probe hole punching (needed so decommit reads zeros and gives the space back) */
    if (ftruncate(fd, 1 << 20)) { rt64_log("pagefile: cannot size the file in %s (errno %d); not used", dir, errno); close(fd); return; }
    if (fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 0, 1 << 20)) {
        /* e.g. an SD card through Android's FUSE layer: still usable, but freed memory is written
         * as zeros instead of given back */
        rt64_log("pagefile: %s cannot punch holes (errno %d); freed memory will be zero-filled instead", dir, errno);
        g_pf_punch = 0;
    }
    g_pf_fd = fd;
    rt64_log("pagefile: on, %s (%llu MB free), up to %zu MB on disk; reservations of %zu MB or more are backed by it",
             dir, (unsigned long long)(freeb >> 20), g_pf_limit >> 20, g_pf_min >> 20);
    if (pfm_on() && !g_pf_punch) { g_pf_managed = 0; rt64_log("pagefile: cannot punch holes, so not managed by the port (shared mapping as before)"); }
    pthread_t t; if (!pthread_create(&t, NULL, g_pf_managed == 1 ? pf_manager : pf_flusher, NULL)) pthread_detach(t);
}
/* Back [p, p+sz) (already reserved anonymously) with the page file. Returns the offset or -1. */
static int64_t pf_back_locked(uint8_t *p, size_t sz, int *pfm_out) {
    *pfm_out = -1;
    if (g_pf_fd == -2) pf_init_locked();
    if (g_pf_fd < 0 || sz < g_pf_min) return -1;
    struct stat st;
    size_t used = fstat(g_pf_fd, &st) == 0 ? (size_t)st.st_blocks * 512u : g_pf_mapped;   /* real (sparse) size */
    if (used + sz / 4 > g_pf_limit || g_pf_mapped + sz > g_pf_room) {   /* plain memory (a smaller one later may fit) */
        rt64_log("pagefile: %zu MB reservation left in RAM (page file %zu MB on disk of %zu MB, %zu MB reserved)",
                 sz >> 20, used >> 20, g_pf_limit >> 20, g_pf_mapped >> 20);
        return -1;
    }
    int64_t off = g_pf_next;
    if (g_pf_managed == 1) {                       /* 0.1.140: private chunks, written out by the port (above) */
        int64_t span = (int64_t)((sz + PFC - 1) / PFC) * (PFC + PFC_GAP);
        if (ftruncate(g_pf_fd, off + span)) return -1;
        *pfm_out = pfm_back_locked(p, sz, off);
        if (*pfm_out < 0) return -1;
        g_pf_next = off + span;                    /* a multiple of 64 KB */
    } else {
        if (ftruncate(g_pf_fd, off + (int64_t)sz)) return -1;
        void *m = mmap(p, sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, g_pf_fd, off);
        if (m == MAP_FAILED) {
            /* put the anonymous reservation back */
            mmap(p, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
            return -1;
        }
        g_pf_next = (off + (int64_t)sz + GRAN - 1) & ~(int64_t)(GRAN - 1);
    }
    g_pf_mapped += sz;
    if (g_pf_rand) madvise(p, sz, MADV_RANDOM);
    /* 0.1.138: every one (16 MB+) with the game code that asked for it, so the "waits:" lines' areas can be named */
    static int said;
    if (said < 48) {
        said++;
        rt64_log("pagefile: %zu MB reservation at %p backed by the page file (%zu MB in all)", sz >> 20, (void *)p, g_pf_mapped >> 20);
        rt64_log_guest_stack("pagefile: that reservation");
    }
    return off;
}
/* Throw away the contents of [lo, hi) in region r: zeros on the next read, memory/space freed. */
static void drop_pages(Region *r, uint8_t *lo, uint8_t *hi) {
    if (hi <= lo) return;
    if (r->pfm >= 0) { pfm_each(lo, (size_t)(hi - lo), drop_one, NULL); return; }
    if (r->pf_off >= 0) {
        if (!g_pf_punch || fallocate(g_pf_fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, r->pf_off + (lo - r->base), (off_t)(hi - lo)))
            memset(lo, 0, (size_t)(hi - lo));                       /* cannot happen after the probe; stay correct */
    } else madvise(lo, (size_t)(hi - lo), MADV_DONTNEED);
}

/* 0.1.68: a file read is about to overwrite [p, p+n) completely. If that lies in page-file memory, the
 * whole pages inside it are punched out first, so the read lands in fresh zero pages instead of the
 * kernel first reading the old contents back from the page file (each evicted destination page cost a
 * page-file read before the asset data could be written over it). Only for reads of 64 KB or more. */
/* 0.1.69: off by default — 0.1.68 was killed for low memory at 1.5-1.7 GB within a minute, every run.
 * RT64_PF_PUNCH=1 turns it on. */
void rt64_pf_will_overwrite(void *p, size_t n) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("RT64_PF_PUNCH"); on = e && *e == '1'; }
    if (!on || n < (64u << 10) || g_pf_fd < 0 || !g_pf_punch || g_pf_managed == 1) return;
    uint8_t *lo = (uint8_t *)(((uintptr_t)p + PG - 1) & ~(uintptr_t)(PG - 1));
    uint8_t *hi = (uint8_t *)(((uintptr_t)p + n) & ~(uintptr_t)(PG - 1));
    if (hi <= lo) return;
    pthread_mutex_lock(&g_lock);
    Region *r = find_locked(lo);
    if (r && r->pf_off >= 0 && hi <= r->base + r->size)
        fallocate(g_pf_fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, r->pf_off + (lo - r->base), (off_t)(hi - lo));
    pthread_mutex_unlock(&g_lock);
}

/* ---- 0.1.73 diagnostic (user 20:53, 20:58): where are the open-world streaming settings and the camera
 * clip distances in memory? Both are loaded from the game's data, so they are found by their layout:
 *  - streaming settings (the loader's "Default Tile Radius" config, 0x38 bytes): ints at +0/+4 (display
 *    modes), 8 bools at +0xC..+0x13, bool +0x14, lighting mode +0x18, tile radius +0x1C, load threshold
 *    +0x20, urgency start/end distances (floats) +0x24/+0x28, bool +0x2C, load time budget (float) +0x30;
 *  - camera data ("CamData": HorizontalFOV, NearClip, FarClip, HorizontalLength, 4 floats).
 * Resident committed memory only (mincore; process_vm_readv so a bad page is skipped, never touched).
 * Runs at 60 s and 240 s; logs up to 12 / 24 matches. RT64_TILE_RADIUS
 * writes the tile radius into every streaming-settings match, every 5 s, from the first scan on. */
#include <sys/uio.h>
static int finite_in(float f, float lo, float hi) { return f == f && f >= lo && f <= hi; }
static int match_stream(const uint8_t *b) {
    /* 0.1.74: looser (0.1.73 found nothing): 8 bools, a small tile radius, two distances, a time budget (too loose: 32 false matches) */
    uint32_t u[14]; memcpy(u, b, sizeof u);
    for (int i = 0xC; i <= 0x13; i++) if (b[i] > 1) return 0;
    if (u[7] < 1 || u[7] > 64) return 0;
    float f24, f28, f30; memcpy(&f24, b + 0x24, 4); memcpy(&f28, b + 0x28, 4); memcpy(&f30, b + 0x30, 4);
    if (!finite_in(f24, 1.0f, 5000.0f) || !finite_in(f28, 0.5f, 5000.0f) || !finite_in(f30, 0.0001f, 10.0f)) return 0;
    return 1;
}
static int match_cam(const uint8_t *b) {
    float f[4]; memcpy(f, b, 16);
    int fov = finite_in(f[0], 0.3f, 3.2f) || finite_in(f[0], 20.0f, 150.0f);
    return fov && finite_in(f[1], 0.01f, 2.0f) && finite_in(f[2], 200.0f, 100000.0f) && f[2] > 100.0f * f[1] && finite_in(f[3], -1000.0f, 1000.0f);
}
#define SCAN_MAXHIT 32
static uint8_t *g_stream_hit[SCAN_MAXHIT]; static int g_nstream;
static void settings_scan(int pass) {
    pthread_mutex_lock(&g_lock);
    int n = g_nreg; Region *rs = malloc(sizeof(Region) * (n ? n : 1));
    if (rs) memcpy(rs, g_reg, sizeof(Region) * n);
    pthread_mutex_unlock(&g_lock);
    if (!rs) return;
    static uint8_t page[PG + 64];
    unsigned char vec[256];
    int ncam = 0; size_t scanned = 0; g_nstream = 0;
    for (int i = 0; i < n; i++) {
        Region *r = &rs[i];
        for (size_t off = 0; off < r->size; off += 256 * (size_t)PG) {
            size_t chunk = r->size - off < 256 * (size_t)PG ? r->size - off : 256 * (size_t)PG;
            if (mincore(r->base + off, chunk, vec)) continue;
            for (size_t p = 0; p < chunk / PG; p++) {
                if (!(vec[p] & 1)) continue;
                size_t po = off + p * PG;
                if (r->committed && !r->committed[po / PG]) continue;
                struct iovec li = { page, PG }, ri = { r->base + po, PG };
                if (process_vm_readv(getpid(), &li, 1, &ri, 1, 0) != (ssize_t)PG) continue;
                scanned += PG;
                for (size_t k = 0; k + 0x38 <= PG; k += 4) {
                    if (g_nstream < SCAN_MAXHIT && match_stream(page + k)) {
                        uint8_t *a = r->base + po + k; const uint8_t *b = page + k;
                        int32_t v[14]; memcpy(v, b, sizeof v); float f24, f28, f30; memcpy(&f24, b + 0x24, 4); memcpy(&f28, b + 0x28, 4); memcpy(&f30, b + 0x30, 4);
                        g_stream_hit[g_nstream++] = a;
                        rt64_log("settings scan %d: streaming settings? at %p (%s): modes %d/%d, bools %02x%02x%02x%02x%02x%02x%02x%02x, lighting %d, TILE RADIUS %d, load threshold %u, urgency %.1f..%.1f m, wait %d, load budget %.4f s",
                                 pass, (void *)a, r->type == MEM_IMAGE ? "game image" : "heap", v[0], v[1], b[12], b[13], b[14], b[15], b[16], b[17], b[18], b[19], v[6], v[7], (unsigned)v[8], f24, f28, v[11], f30);
                    }
                    if (ncam < 24 && r->type != MEM_IMAGE && match_cam(page + k)) {   /* 0.1.74: the image matches were constants */
                        float f[4]; memcpy(f, page + k, 16); ncam++;
                        rt64_log("settings scan %d: camera data? at %p (%s): fov %.3f, near %.3f, FAR %.1f, length %.2f",
                                 pass, (void *)(r->base + po + k), r->type == MEM_IMAGE ? "game image" : "heap", f[0], f[1], f[2], f[3]);
                    }
                }
            }
        }
    }
    rt64_log("settings scan %d: %zu MB resident memory searched, %d streaming-settings and %d camera candidates", pass, scanned >> 20, g_nstream, ncam);
    free(rs);
}
static void *settings_thread(void *arg) {
    (void)arg;
    /* 0.1.75: the radius is never written any more: in log 56038d06 the loose pattern matched 32 unrelated
       blocks and 15 of them were overwritten. Logging only, until one match is confirmed. */
    int radius = 0;
    sleep(60); settings_scan(1);
    {   /* 0.1.79: the real settings globals (found from the game's debug menu builder f_141F662F0) */
        const float *ib = (const float *)(uintptr_t)0x147A87E60ull;   /* Zone/Asset instantiation budget min/max, +0x10 */
        const float *ls = (const float *)(uintptr_t)0x147C8C148ull;   /* loader settings */
        rt64_log("settings: instantiation budgets zone %.3f..%.3f, asset %.3f..%.3f, +0x10 %.3f; loader: unit distance %d, urgency %d..%d, load budget %.3f s",
                 ib[0], ib[1], ib[2], ib[3], ib[4], ((const int *)ls)[2], ((const int *)ls)[9], ((const int *)ls)[10], ls[12]);
    }
    for (int t = 60; t < 240; t += 5) {
        if (radius > 0) for (int i = 0; i < g_nstream; i++) {
            int32_t v; struct iovec li = { &v, 4 }, ri = { g_stream_hit[i] + 0x1C, 4 };
            if (process_vm_readv(getpid(), &li, 1, &ri, 1, 0) == 4 && v != radius && v >= 1 && v <= 64) {
                int32_t w = radius; struct iovec lw = { &w, 4 };
                if (process_vm_writev(getpid(), &lw, 1, &ri, 1, 0) == 4 && t == 60) rt64_log("settings: tile radius %d -> %d at %p", v, radius, (void *)g_stream_hit[i]);
            }
        }
        sleep(5);
    }
    settings_scan(2);
    for (;;) {
        if (radius > 0) for (int i = 0; i < g_nstream; i++) {
            int32_t v; struct iovec li = { &v, 4 }, ri = { g_stream_hit[i] + 0x1C, 4 };
            if (process_vm_readv(getpid(), &li, 1, &ri, 1, 0) == 4 && v != radius && v >= 1 && v <= 64) {
                int32_t w = radius; struct iovec lw = { &w, 4 }; process_vm_writev(getpid(), &lw, 1, &ri, 1, 0);
            }
        }
        sleep(5);
    }
    return NULL;
}
/* ---- 0.1.103: harsh draw distance (TJ: "harsh draw distance, for both loading and rendering") ----
 * The game's RenderSettingsUser block (reflected class, 0x198 bytes; field table at 0x144F0CD00, offsets at
 * 0x144F0DCC0, defaults from its constructor f_141B4FC60) holds the distances at which model instances go
 * into "hibernation" (drawn as cheap stand-ins, not as full models):
 *   +0x2C/+0x30 HibernateInstLongDrawDistance (5120 / 60 Hz), +0x34/+0x38 HibernateInstDrawDistance (1280),
 *   +0x3C/+0x40 HibernateInstOffScrDrawDistance (300), +0x44/+0x48 HibernateFXDrawDistance (256).
 * The block is made from a config asset at run time, so it is found by its layout in resident memory and
 * those eight distances are multiplied by RT64_DRAWDIST (1 = off),
 * then held there every 5 s. Impostor distances (far buildings) are left alone. */
static int match_rsu(const uint8_t *b) {
    for (int i = 0; i <= 0xa; i++) if (b[i] > 1) return 0;
    int32_t i0c, i10, i14, i60, i70, i74, i78, i7c, i80;
    memcpy(&i0c, b + 0x0c, 4); memcpy(&i10, b + 0x10, 4); memcpy(&i14, b + 0x14, 4); memcpy(&i60, b + 0x60, 4);
    memcpy(&i70, b + 0x70, 4); memcpy(&i74, b + 0x74, 4); memcpy(&i78, b + 0x78, 4); memcpy(&i7c, b + 0x7c, 4); memcpy(&i80, b + 0x80, 4);
    if (i0c <= 0 || i0c > (1 << 24) || i10 <= 0 || i10 > (1 << 24) || i14 <= 0 || i14 > (1 << 24)) return 0;
    if (i60 <= 0 || i60 > 100000 || i70 < 0 || i70 > 4096 || i74 < 0 || i74 > 1000 || i78 <= 0 || i78 > 64 || i7c < 0 || i7c > 65536 || i80 < 0 || i80 > 4096) return 0;
    if (b[0x84] > 1) return 0;
    for (int o = 0x18; o <= 0x5c; o += 4) { float f; memcpy(&f, b + o, 4); if (!finite_in(f, 0.001f, 200000.0f)) return 0; }
    for (int o = 0x64; o <= 0x6c; o += 4) { float f; memcpy(&f, b + o, 4); if (!finite_in(f, 0.0f, 100000.0f)) return 0; }
    for (int o = 0x88; o <= 0xb4; o += 4) { float f; memcpy(&f, b + o, 4); if (!finite_in(f, 0.0f, 100000.0f)) return 0; }
    float l, n; memcpy(&l, b + 0x2c, 4); memcpy(&n, b + 0x34, 4);
    return l >= n;                                           /* long distance >= normal distance */
}
#define RSU_MAX 4
static void *drawdist_thread(void *arg) {
    (void)arg;
    const char *e = getenv("RT64_DRAWDIST");
    float mul = e ? (float)atof(e) : 1.0f;      /* 0.1.104: off by default (0.1.103 ran x0.3: slower, more stand-ins drawn) */
    if (!(mul > 0.0f) || mul >= 1.0f) { rt64_log("drawdist: off (x%.2f)", mul); return NULL; }
    uint8_t *hit[RSU_MAX]; float orig[RSU_MAX][8]; int nh = 0;
    static const int when[] = { 8, 15, 30, 45, 60, 90, 120, 180 };
    static uint8_t page[2 * PG];
    unsigned char vec[256];
    int t = 0;
    /* 0.1.103 log: the block is the game's static one at 0x147A89150; checked first each time */
    for (int w = 0; w < (int)(sizeof when / sizeof when[0]) && !nh; w++) {
        {
            static uint8_t blk[0x198]; uint8_t *fx = (uint8_t *)(uintptr_t)0x147A89150ull;
            struct iovec lb = { blk, sizeof blk }, rb = { fx, sizeof blk };
            sleep((unsigned)(when[w] - t)); t = when[w];
            if (process_vm_readv(getpid(), &lb, 1, &rb, 1, 0) == (ssize_t)sizeof blk && match_rsu(blk)) {
                hit[nh] = fx; memcpy(orig[nh], blk + 0x2c, sizeof orig[nh]);
                rt64_log("drawdist: render settings at %p (game image): hibernate distances long %.0f/%.0f, normal %.0f/%.0f, off-screen %.0f/%.0f, effects %.0f/%.0f",
                         (void *)fx, orig[0][0], orig[0][1], orig[0][2], orig[0][3], orig[0][4], orig[0][5], orig[0][6], orig[0][7]);
                nh = 1; break;
            }
        }
        pthread_mutex_lock(&g_lock);
        int n = g_nreg; Region *rs = malloc(sizeof(Region) * (n ? n : 1));
        if (rs) memcpy(rs, g_reg, sizeof(Region) * n);
        pthread_mutex_unlock(&g_lock);
        if (!rs) continue;
        for (int i = 0; i < n && nh < RSU_MAX; i++) {
            Region *r = &rs[i];
            for (size_t off = 0; off < r->size && nh < RSU_MAX; off += 256 * (size_t)PG) {
                size_t chunk = r->size - off < 256 * (size_t)PG ? r->size - off : 256 * (size_t)PG;
                if (mincore(r->base + off, chunk, vec)) continue;
                for (size_t p = 0; p < chunk / PG && nh < RSU_MAX; p++) {
                    if (!(vec[p] & 1)) continue;
                    size_t po = off + p * PG;
                    if (r->committed && !r->committed[po / PG]) continue;
                    /* this page and the next (a block may cross the page end; 0x198 bytes) */
                    struct iovec li = { page, 2 * PG }, ri = { r->base + po, 2 * PG };
                    size_t have = po + 2 * PG <= r->size ? 2 * PG : PG;
                    li.iov_len = ri.iov_len = have;
                    if (process_vm_readv(getpid(), &li, 1, &ri, 1, 0) != (ssize_t)have) continue;
                    for (size_t k = 0; k < PG && k + 0x198 <= have; k += 8) {
                        if (!match_rsu(page + k)) continue;
                        hit[nh] = r->base + po + k;
                        memcpy(orig[nh], page + k + 0x2c, sizeof orig[nh]);
                        rt64_log("drawdist: render settings at %p (%s): hibernate distances long %.0f/%.0f, normal %.0f/%.0f, off-screen %.0f/%.0f, effects %.0f/%.0f",
                                 (void *)hit[nh], r->type == MEM_IMAGE ? "game image" : "heap", orig[nh][0], orig[nh][1], orig[nh][2], orig[nh][3],
                                 orig[nh][4], orig[nh][5], orig[nh][6], orig[nh][7]);
                        nh++;
                        if (nh >= RSU_MAX) break;
                    }
                }
            }
        }
        free(rs);
    }
    if (!nh) { rt64_log("drawdist: render settings not found in %d s; draw distance left as it is", t); return NULL; }
    rt64_log("drawdist: %d block(s); model draw distances x%.2f (RT64_DRAWDIST, 1 = off)", nh, mul);
    for (;;) {
        for (int i = 0; i < nh; i++) {
            float cur[8], want[8];
            static uint8_t blk[0x198];
            struct iovec lb = { blk, sizeof blk }, rb = { hit[i], sizeof blk };
            /* still the settings block? (freed and reused memory is never written) */
            if (process_vm_readv(getpid(), &lb, 1, &rb, 1, 0) != (ssize_t)sizeof blk || !match_rsu(blk)) continue;
            memcpy(cur, blk + 0x2c, sizeof cur);
            struct iovec ri = { hit[i] + 0x2c, sizeof cur };
            int differs = 0;
            for (int j = 0; j < 8; j++) {
                want[j] = orig[i][j] * mul;
                /* the game set a new value itself (another config): take it as the new original */
                if (cur[j] != want[j] && finite_in(cur[j], 0.001f, 200000.0f) && fabsf(cur[j] - want[j]) > 0.01f) {
                    if (cur[j] != orig[i][j]) orig[i][j] = cur[j];
                    want[j] = orig[i][j] * mul; differs = 1;
                }
            }
            if (!differs) continue;
            struct iovec lw = { want, sizeof want };
            process_vm_writev(getpid(), &lw, 1, &ri, 1, 0);
        }
        sleep(5);
    }
    return NULL;
}

void rt64_settings_scan_start(void) {
    pthread_t t; if (!pthread_create(&t, NULL, settings_thread, NULL)) pthread_detach(t);
    pthread_t t2; if (!pthread_create(&t2, NULL, drawdist_thread, NULL)) pthread_detach(t2);
}
/* 0.1.139: which of the game's heaps a big reservation is, from the return address of the heap set-up call on the
 * guest stack (Spider-Man.exe's memory system creates them from its memory table at 0x141757544..; names are the
 * exe's own strings). TJ's 0.1.138 log (67eb8ea2): the main thread waited 10.6-12.3 s of every 20 s for storage,
 * ~30% of it on InitAllocator, ~20% on DynamicHeap, ~10% on ComponentHeap, ~10% on AssetHeap, ~6% on FileSystem,
 * while only 300-410 MB of the page file stayed in memory. DynamicHeap and ComponentHeap (and the small DDLHeap) are
 * the game's live objects, read and written all the time (so is the Physics heap): they now stay ordinary memory, which Android compresses
 * into zRAM when cold and gets back in microseconds, instead of writing to storage and reading back in milliseconds.
 * The big, mostly-read heaps stay in the page file. RT64_PF_HOT_HEAPS_RAM=0 puts them back in the page file.
 * Why writes matter too: when reclaim meets dirty file pages it wakes the kernel's flusher to write back *all* dirty
 * pages of the device (wb_start_writeback), so page-file memory the game keeps changing is written to storage again
 * and again (0.1.138: 0.6-0.9 GB written per 20 s). Ordinary memory is only written out when it is really evicted. */
typedef struct { uint64_t ret; const char *name; int ram; } HeapId;
static const HeapId g_heaps[] = {
    { 0x141757589ull, "InitAllocator", 0 }, { 0x141757630ull, "DynamicHeap", 1 }, { 0x1417576C9ull, "ComponentHeap", 1 },
    { 0x141757702ull, "DDLHeap", 1 },       { 0x1417578AFull, "AssetHeap", 0 },   { 0x1416D81DCull, "FileSystem", 0 },
    { 0x14181EA61ull, "Physics", 1 },       /* 183 MB, created at 0x14181EA5C (name string at 0x143D0A378): simulated every frame */
};
static int heap_of_caller(void) {
    RtThread *t = rt64_thread_current();
    if (!t) return -1;
    uint64_t sp = t->cpu.r[4], hi = (uint64_t)(uintptr_t)t->stack_hi;
    int n = 0;
    for (uint64_t q = sp & ~7ull; q + 8 <= hi && q < sp + 8192 && n < 48; q += 8) {
        uint64_t v = *(const uint64_t *)(uintptr_t)q;
        if (!rt64_in_image(v)) continue;
        n++;
        for (int k = 0; k < (int)(sizeof g_heaps / sizeof *g_heaps); k++) if (v == g_heaps[k].ret) return k;
    }
    return -1;
}
static int hot_heaps_ram(void) { static int v = -1; if (v < 0) { const char *e = getenv("RT64_PF_HOT_HEAPS_RAM"); v = !(e && *e == '0'); } return v; }
static void *k_VirtualAlloc(void *addr, size_t size, DWORD type, DWORD prot) {
    if (!size) { w64_set_last_error(ERROR_INVALID_PARAMETER); return NULL; }
    uint8_t *a = addr;
    pthread_mutex_lock(&g_lock);
    void *ret = NULL;
    if ((type & MEM_RESERVE) || !a) {
        uint8_t *want = a ? (uint8_t *)((uintptr_t)a & ~(uintptr_t)(GRAN - 1)) : NULL;
        size_t sz = ((a ? (size_t)(a - want) : 0) + size + PG - 1) & ~(size_t)(PG - 1);
        uint8_t *p = map_range(want, sz);
        if (!p) { w64_set_last_error(want ? ERROR_INVALID_ADDRESS : ERROR_NOT_ENOUGH_MEMORY); goto out; }
        int hk = sz >= g_pf_min ? heap_of_caller() : -1;
        int64_t off = -1;
        if (hk >= 0 && g_heaps[hk].ram && hot_heaps_ram() && g_pf_fd != -1)
            rt64_log("pagefile: %zu MB reservation at %p is the game's %s: kept in RAM (zRAM when cold), not the page file", sz >> 20, (void *)p, g_heaps[hk].name);
        int pfm = -1;
        if (!(hk >= 0 && g_heaps[hk].ram && hot_heaps_ram() && g_pf_fd != -1)) off = pf_back_locked(p, sz, &pfm);
        Region *r = add_locked(p, sz, prot, MEM_PRIVATE, 0);
        r->pf_off = off; r->pfm = pfm;
        r->name = hk >= 0 ? g_heaps[hk].name : NULL;
        if (pfm >= 0 && r->name && !strcmp(r->name, "FileSystem")) g_pfm[pfm].first = 1;
        if (type & MEM_COMMIT) memset(r->committed, 1, sz / PG);
        ret = p;
    } else if (type & (MEM_COMMIT | MEM_RESET)) {
        Region *r = find_locked(a);
        if (!r) { w64_set_last_error(ERROR_INVALID_ADDRESS); goto out; }
        uint8_t *lo = (uint8_t *)((uintptr_t)a & ~(uintptr_t)(PG - 1));
        uint8_t *hi = (uint8_t *)(((uintptr_t)a + size + PG - 1) & ~(uintptr_t)(PG - 1));
        if (hi > r->base + r->size) { w64_set_last_error(ERROR_INVALID_ADDRESS); goto out; }
        if (type & MEM_RESET) drop_pages(r, lo, hi);
        else if (r->committed) memset(r->committed + (lo - r->base) / PG, 1, (size_t)(hi - lo) / PG);
        ret = lo;
    } else w64_set_last_error(ERROR_INVALID_PARAMETER);
out:
    pthread_mutex_unlock(&g_lock);
    return ret;
}
static BOOL k_VirtualFree(void *addr, size_t size, DWORD type) {
    uint8_t *a = addr;
    pthread_mutex_lock(&g_lock);
    Region *r = find_locked(a);
    BOOL ok = FALSE;
    if (!r || r->type == MEM_IMAGE) { w64_set_last_error(ERROR_INVALID_ADDRESS); goto out; }
    if (type & MEM_RELEASE) {
        if (a != r->base || size) { w64_set_last_error(ERROR_INVALID_PARAMETER); goto out; }
        if (r->pfm >= 0) { pfm_release_locked(r->pfm); g_pf_mapped -= r->size; }
        else if (r->pf_off >= 0) { drop_pages(r, r->base, r->base + r->size); g_pf_mapped -= r->size; }
        munmap(r->base, r->size);
        if (r->committed) rt64_munmap(r->committed, ((r->size / PG) + 4095) & ~(size_t)4095);
        *r = g_reg[--g_nreg];
        ok = TRUE;
    } else if (type & MEM_DECOMMIT) {
        uint8_t *lo = (uint8_t *)((uintptr_t)a & ~(uintptr_t)(PG - 1));
        uint8_t *hi = size ? (uint8_t *)(((uintptr_t)a + size + PG - 1) & ~(uintptr_t)(PG - 1)) : r->base + r->size;
        if (hi > r->base + r->size) hi = r->base + r->size;
        drop_pages(r, lo, hi);
        if (r->committed) memset(r->committed + (lo - r->base) / PG, 0, (size_t)(hi - lo) / PG);
        ok = TRUE;
    } else w64_set_last_error(ERROR_INVALID_PARAMETER);
out:
    pthread_mutex_unlock(&g_lock);
    return ok;
}
static BOOL k_VirtualProtect(void *addr, size_t size, DWORD prot, DWORD *old) {
    (void)size;
    pthread_mutex_lock(&g_lock);
    Region *r = find_locked(addr);
    if (old) *old = r ? r->alloc_protect : PAGE_READWRITE;
    pthread_mutex_unlock(&g_lock);
    (void)prot;
    return TRUE;
}
typedef struct {
    uint64_t BaseAddress, AllocationBase; uint32_t AllocationProtect; uint16_t PartitionId, pad0;
    uint64_t RegionSize; uint32_t State, Protect, Type, pad1;
} MBI;
static size_t k_VirtualQuery(const void *addr, MBI *m, size_t len) {
    if (!m || len < sizeof(MBI)) { w64_set_last_error(ERROR_INVALID_PARAMETER); return 0; }
    const uint8_t *a = (const uint8_t *)((uintptr_t)addr & ~(uintptr_t)(PG - 1));
    memset(m, 0, sizeof *m);
    pthread_mutex_lock(&g_lock);
    Region *r = find_locked(a);
    if (!r) {
        /* free: up to the next known region */
        const uint8_t *next = (const uint8_t *)(uintptr_t)0x7FFFFFFF0000ull;
        for (int i = 0; i < g_nreg; i++) if (g_reg[i].base > a && g_reg[i].base < next) next = g_reg[i].base;
        m->BaseAddress = (uint64_t)(uintptr_t)a; m->RegionSize = (uint64_t)(next - a);
        m->State = MEM_FREE; m->Protect = PAGE_NOACCESS;
    } else {
        size_t pg = (size_t)(a - r->base) / PG, np = r->size / PG, e = pg;
        uint8_t st = r->committed ? r->committed[pg] : 1;
        while (e < np && (r->committed ? r->committed[e] : 1) == st) e++;
        m->BaseAddress = (uint64_t)(uintptr_t)a; m->AllocationBase = (uint64_t)(uintptr_t)r->base;
        m->AllocationProtect = r->alloc_protect; m->RegionSize = (uint64_t)(e - pg) * PG;
        m->State = st ? MEM_COMMIT : MEM_RESERVE; m->Protect = st ? r->alloc_protect : 0; m->Type = r->type;
    }
    pthread_mutex_unlock(&g_lock);
    return sizeof(MBI);
}
static BOOL k_VirtualLock(void *a, size_t n) { (void)a; (void)n; return TRUE; }
static BOOL k_VirtualUnlock(void *a, size_t n) { (void)a; (void)n; return TRUE; }
static BOOL k_FlushInstructionCache(HANDLE p, const void *a, size_t n) { (void)p; (void)a; (void)n; return TRUE; }
static BOOL k_PrefetchVirtualMemory(HANDLE p, size_t n, void *e, DWORD f) { (void)p; (void)n; (void)e; (void)f; return TRUE; }

typedef struct {
    uint16_t wProcessorArchitecture, wReserved; uint32_t dwPageSize;
    uint64_t lpMinimumApplicationAddress, lpMaximumApplicationAddress, dwActiveProcessorMask;
    uint32_t dwNumberOfProcessors, dwProcessorType, dwAllocationGranularity;
    uint16_t wProcessorLevel, wProcessorRevision;
} SYSINFO;
static void k_GetSystemInfo(SYSINFO *s) {
    memset(s, 0, sizeof *s);
    s->wProcessorArchitecture = 9;             /* PROCESSOR_ARCHITECTURE_AMD64 */
    s->dwPageSize = PG; s->dwAllocationGranularity = GRAN;
    s->lpMinimumApplicationAddress = 0x10000; s->lpMaximumApplicationAddress = 0x7FFFFFFEFFFFull;
    uint32_t n = k32_ncpu();   /* the kernel32 module's count (same as its GetLogicalProcessorInformation) */
    s->dwNumberOfProcessors = n; s->dwActiveProcessorMask = n >= 64 ? ~0ull : (1ull << n) - 1;
    s->dwProcessorType = 8664; s->wProcessorLevel = 6; s->wProcessorRevision = 0x9E0A;
}

const W64Shim rt64_virt_shims[] = {
#define S(n) { "KERNEL32.dll", #n, (W64Fn)k_##n }
    S(VirtualAlloc), S(VirtualFree), S(VirtualProtect), S(VirtualQuery), S(VirtualLock), S(VirtualUnlock),
    S(FlushInstructionCache), S(PrefetchVirtualMemory), S(GetSystemInfo),
    { "KERNEL32.dll", "GetNativeSystemInfo", (W64Fn)k_GetSystemInfo },
#undef S
    { NULL, NULL, NULL }
};

/* Memory log helper: the VirtualAlloc regions of 32 MB or more with the most pages in RAM
 * (mincore), so a low-memory kill can be traced to the game's pools by their size
 * (its budget table: AssetHeap 828 MB, FileSystem 680 MB, InitAllocator 660 MB, ...). */
/* Memory report (main_android.c every 5 s): from /proc/self/smaps, resident + swapped (zRAM) per
 * mapping. The game's own VirtualAlloc regions of 32 MB or more are listed by size (they match the
 * budget table: 680 FileSystem, 828 AssetHeap, ...); everything else is grouped by mapping name
 * (scudo/malloc heaps, vkd3d, the GPU driver, unnamed anonymous memory). mincore() could not see
 * pages that had gone to zRAM, which is where most of the memory went. */
void rt64_virt_report(void) {
    typedef struct { uint8_t *base; size_t size, rss, swap; } Reg;
    typedef struct { char name[48]; size_t rss, swap; } Oth;
    static Reg reg[64]; int nr = 0;
    static Oth oth[1024]; int no = 0;   /* an Android process has hundreds of mapping names */
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_nreg && nr < 64; i++) {
        Region *r = &g_reg[i];
        if (r->type == MEM_IMAGE || r->size < (32u << 20)) continue;
        reg[nr].base = r->base; reg[nr].size = r->size; reg[nr].rss = reg[nr].swap = 0; nr++;
    }
    pthread_mutex_unlock(&g_lock);
    FILE *f = fopen("/proc/self/smaps", "r");
    if (!f) return;
    char line[512]; uintptr_t lo = 0; int cur_reg = -1; int cur_oth = -1; size_t tot_rss = 0, tot_swap = 0;
    while (fgets(line, sizeof line, f)) {
        unsigned long a0, a1;
        char perms[8], dev[16]; unsigned long off, ino; int namepos = 0;
        if (sscanf(line, "%lx-%lx %7s %lx %15s %lu %n", &a0, &a1, perms, &off, dev, &ino, &namepos) >= 6) {
            lo = a0; cur_reg = -1; cur_oth = -1;
            for (int i = 0; i < nr; i++) if (lo >= (uintptr_t)reg[i].base && lo < (uintptr_t)reg[i].base + reg[i].size) { cur_reg = i; break; }
            if (cur_reg < 0) {
                char nm[48] = "anonymous";
                if (namepos > 0) {
                    char *n = line + namepos; n[strcspn(n, "\n")] = 0;
                    if (*n) { const char *sl = strrchr(n, '/'); snprintf(nm, sizeof nm, "%s", (sl && n[0] == '/') ? sl + 1 : n); }
                }
                for (int i = 0; i < no; i++) if (!strcmp(oth[i].name, nm)) { cur_oth = i; break; }
                if (cur_oth < 0 && no < 1024) { cur_oth = no++; snprintf(oth[cur_oth].name, sizeof oth[cur_oth].name, "%s", nm); oth[cur_oth].rss = oth[cur_oth].swap = 0; }
            }
            continue;
        }
        size_t kb;
        if (sscanf(line, "Rss: %zu kB", &kb) == 1) {
            tot_rss += kb;
            if (cur_reg >= 0) reg[cur_reg].rss += kb; else if (cur_oth >= 0) oth[cur_oth].rss += kb;
        } else if (sscanf(line, "Swap: %zu kB", &kb) == 1) {
            tot_swap += kb;
            if (cur_reg >= 0) reg[cur_reg].swap += kb; else if (cur_oth >= 0) oth[cur_oth].swap += kb;
        }
    }
    fclose(f);
    (void)lo;
    /* sort both by rss + swap */
    for (int i = 0; i < nr; i++) for (int j = i + 1; j < nr; j++)
        if (reg[j].rss + reg[j].swap > reg[i].rss + reg[i].swap) { Reg t = reg[i]; reg[i] = reg[j]; reg[j] = t; }
    for (int i = 0; i < no; i++) for (int j = i + 1; j < no; j++)
        if (oth[j].rss + oth[j].swap > oth[i].rss + oth[i].swap) { Oth t = oth[i]; oth[i] = oth[j]; oth[j] = t; }
    char out[900]; int n = 0;
    for (int i = 0; i < nr && i < 10 && n < (int)sizeof out - 80; i++)
        n += snprintf(out + n, sizeof out - n, "%s%zu MB region: %zu+%zu", i ? ", " : "", reg[i].size >> 20, reg[i].rss >> 10, reg[i].swap >> 10);
    rt64_log("memory: process total %zu MB in RAM + %zu MB in zRAM; game regions (RAM+zRAM MB): %s", tot_rss >> 10, tot_swap >> 10, n ? out : "none");
    n = 0;
    for (int i = 0; i < no && i < 12 && n < (int)sizeof out - 80; i++)
        n += snprintf(out + n, sizeof out - n, "%s%s %zu+%zu", i ? ", " : "", oth[i].name, oth[i].rss >> 10, oth[i].swap >> 10);
    rt64_log("memory: other mappings (RAM+zRAM MB): %s", out);
}

/* 0.1.102: how much of each big game pool is really used: committed by the game (its VirtualAlloc
 * commits) and in RAM now (mincore; page-file pages that were dropped read as not in RAM). Cheap:
 * a byte per page from the commit map and mincore, no /proc/self/smaps (that stalls page faults). */
void rt64_pool_report(void) {
    const char *rt64_budget_pool_name(size_t bytes) __attribute__((weak));
    typedef struct { uint8_t *base; size_t size, committed; } P;
    P ps[24]; int np = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_nreg && np < 24; i++) {
        Region *r = &g_reg[i];
        if (r->type == MEM_IMAGE || r->size < (64u << 20)) continue;
        size_t c = 0, n = r->size / PG;
        if (r->committed) { for (size_t k = 0; k < n; k++) c += r->committed[k] != 0; } else c = n;
        ps[np].base = r->base; ps[np].size = r->size; ps[np].committed = c * PG; np++;
    }
    pthread_mutex_unlock(&g_lock);
    char out[1200]; int o = 0;
    unsigned char vec[256];
    for (int i = 0; i < np && o < (int)sizeof out - 96; i++) {
        size_t ram = 0;
        for (size_t off = 0; off < ps[i].size; off += 256 * (size_t)PG) {
            size_t chunk = ps[i].size - off < 256 * (size_t)PG ? ps[i].size - off : 256 * (size_t)PG;
            if (mincore(ps[i].base + off, chunk, vec)) break;     /* released meanwhile */
            for (size_t p = 0; p < chunk / PG; p++) ram += vec[p] & 1;
        }
        const char *nm = rt64_budget_pool_name ? rt64_budget_pool_name(ps[i].size) : NULL;
        o += snprintf(out + o, sizeof out - o, "%s%s %zu MB: %zu used, %zu in RAM", i ? "; " : "",
                      nm ? nm : "region", ps[i].size >> 20, ps[i].committed >> 20, (ram * PG) >> 20);
    }
    rt64_log("pools (game reservations of 64 MB or more): %s", np ? out : "none");
}

/* 0.1.136: which of the game's big memory areas the storage reads come from. TJ's 0.1.135 run: the main game
 * thread read ~100k pages back from storage every 20 s with only 3-7 s of CPU, and libmain's code stayed fully in
 * memory (none read back), so the reads are game data. Every 20 s (memory watcher): for each reservation of 16 MB
 * or more (page-file backed or plain memory), how much of it is in memory (mincore) and how many of its pages are
 * in memory now that were not 20 s before (read back, or touched for the first time); the eight with the most. */
typedef struct { uint8_t *base; size_t size; int pf; uint8_t *prev; } PfTrack;   /* prev: one bit per page */
static PfTrack g_pft[96]; static int g_npft;
static uint8_t *g_pf_vec; static size_t g_pf_vecn;                  /* mincore's answer, reused */
typedef struct { uint8_t *base; size_t size; int pf; size_t in, back, com; const char *name; } PfRow;
static int pfrow_cmp(const void *a, const void *b) {
    const PfRow *x = a, *y = b; return x->back < y->back ? 1 : x->back > y->back ? -1 : 0;
}
void rt64_pf_report(double secs) {
    if (g_pf_managed == 1 && g_pf_fd >= 0) pfm_report(secs);
    struct { uint8_t *b; size_t n; int pf; size_t com; const char *name; } snap[96]; int ns = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_nreg && ns < 96; i++)
        if (g_reg[i].size >= (16u << 20) && g_reg[i].type != MEM_IMAGE) {
            snap[ns].b = g_reg[i].base; snap[ns].n = g_reg[i].size; snap[ns].pf = g_reg[i].pf_off >= 0; snap[ns].name = g_reg[i].name;
            size_t c = 0, np = g_reg[i].size / PG;
            if (!g_reg[i].committed) c = np;
            else {                                                   /* one byte per page, 0 or 1: 8 pages per load */
                const uint8_t *cm = g_reg[i].committed; size_t k = 0;
                for (; k + 8 <= np; k += 8) { uint64_t w; memcpy(&w, cm + k, 8); c += (size_t)__builtin_popcountll(w & 0x0101010101010101ull); }
                for (; k < np; k++) c += cm[k] != 0;
            }
            snap[ns].com = c; ns++;
        }
    pthread_mutex_unlock(&g_lock);
    PfRow rows[96]; int nr = 0; size_t tin = 0, tback = 0, pin = 0, pback = 0;
    for (int i = 0; i < ns; i++) {
        PfTrack *t = NULL;
        for (int k = 0; k < g_npft; k++) if (g_pft[k].base == snap[i].b && g_pft[k].size == snap[i].n) { t = &g_pft[k]; break; }
        size_t np = snap[i].n / PG;
        if (!t) {
            if (g_npft == 96) continue;
            t = &g_pft[g_npft]; t->prev = calloc((np + 7) / 8, 1);
            if (!t->prev) continue;
            t->base = snap[i].b; t->size = snap[i].n; t->pf = snap[i].pf; g_npft++;
        }
        if (np > g_pf_vecn) { uint8_t *v = realloc(g_pf_vec, np); if (!v) continue; g_pf_vec = v; g_pf_vecn = np; }
        if (mincore(t->base, t->size, (unsigned char *)g_pf_vec)) continue;   /* released meanwhile */
        size_t in = 0, back = 0;
        for (size_t p = 0; p < np; p++) {
            int r = g_pf_vec[p] & 1, was = (t->prev[p >> 3] >> (p & 7)) & 1;
            in += (size_t)r; back += (size_t)(r && !was);
            if (r != was) t->prev[p >> 3] ^= (uint8_t)(1u << (p & 7));
        }
        rows[nr].base = t->base; rows[nr].size = t->size; rows[nr].pf = t->pf; rows[nr].in = in; rows[nr].back = back;
        rows[nr].com = snap[i].com; rows[nr].name = snap[i].name; nr++;
        tin += in; tback += back; if (t->pf) { pin += in; pback += back; }
    }
    /* forget areas that are gone */
    for (int k = 0; k < g_npft; ) {
        int live = 0; for (int i = 0; i < ns; i++) if (snap[i].b == g_pft[k].base && snap[i].n == g_pft[k].size) { live = 1; break; }
        if (live) { k++; continue; }
        free(g_pft[k].prev); g_pft[k] = g_pft[--g_npft];
    }
    static int first = 1;
    if (first) { first = 0; return; }                   /* the first pass only takes the snapshot */
    qsort(rows, (size_t)nr, sizeof rows[0], pfrow_cmp);
    char line[1000]; int o = snprintf(line, sizeof line, "memory areas 16 MB+: %.0f MB in memory, %.0f MB came into memory in %.0f s (page file %.0f MB in, %.0f MB came in); most (MB reserved@address: in memory, came in, committed):",
                                      tin * (double)PG / 1048576.0, tback * (double)PG / 1048576.0, secs, pin * (double)PG / 1048576.0, pback * (double)PG / 1048576.0);
    for (int i = 0; i < nr && i < 10 && o < (int)sizeof line - 96; i++)
        o += snprintf(line + o, sizeof line - o, " %s%s%zu%s@%p: %.0f, %.1f, %.0f;", rows[i].name ? rows[i].name : "", rows[i].name ? " " : "",
                      rows[i].size >> 20, rows[i].pf ? "" : " (RAM)", (void *)rows[i].base,
                      rows[i].in * (double)PG / 1048576.0, rows[i].back * (double)PG / 1048576.0, rows[i].com * (double)PG / 1048576.0);
    rt64_log("%s", line);
}

/* 0.1.137: [p, p+n) inside one page-file reservation: the page file's descriptor and the file offset of p
 * (k32_file.c writes large reads straight into the file, see pf_read there) */
/* 0.1.139: does the kernel's read-around help or hurt the page file? On a page-file fault the kernel reads a whole
 * window of pages around the missing one (read_ahead_kb). TJ's 0.1.138 log: 1.3-6.4k file page faults per 20 s in the
 * whole system brought 95-424k pages back from storage (60-230 per fault, 0.6-2 GB read per 20 s) while the main
 * thread waited 11-12 s of every 20 on storage. Pages read that the game does not touch only push other pages out.
 * MADV_RANDOM makes a fault read just its own page. Both ways are measured in one run: the page-file areas switch
 * between the two every 20 s report, and the "waits:" and "storage" lines say which way that window ran.
 * The archives' read-ahead (for the game's own reads, k32_file.c rt64_io_ra) switches the same way every 40 s, so
 * all four combinations come up equally often.
 * 0.1.140: TJ's 0.1.139 log settled it. Per 20 s of gameplay, page file single pages + archives exact reads:
 * 827-847 MB read, main thread waiting on storage 1.8-3.7 s (2.6 s on average); the other three combinations
 * 4.5-4.75 s on average, and page-file read-around read 1.6-1.8 GB. So that is now the only way it runs.
 * RT64_PF_RA=0: kernel read-ahead always (0.1.138 and before), 1 or unset: never, 2: switch every window (the test).
 * Returns how the window that just ended ran (bit 0: page file single pages, bit 1: archives without read-ahead),
 * -1 when there is no page file. */
_Atomic int rt64_arch_rand;           /* read by k32_file.c before each archive read */
static int pf_ra_mode(void) {         /* first call (pf_init_locked, before any page-file mapping) sets the flags */
    static int mode = -1;
    if (mode < 0) {
        const char *e = getenv("RT64_PF_RA");
        mode = e && *e == '0' ? 0 : e && *e == '2' ? 2 : 1;
        if (mode == 1) { g_pf_rand = 1; atomic_store(&rt64_arch_rand, 1); }
    }
    return mode;
}
int rt64_pf_ra_window(void) {
    static unsigned win;
    int mode = pf_ra_mode();
    if (g_pf_fd < 0) return -1;
    int was = g_pf_rand | (atomic_load(&rt64_arch_rand) ? 2 : 0);
    if (mode != 2) return was;
    win++;
    atomic_store(&rt64_arch_rand, (int)((win >> 1) & 1));
    int pfr = (int)(win & 1);
    if (pfr == (was & 1)) return was;
    struct { uint8_t *b; size_t n; } v[96]; int nv = 0;
    pthread_mutex_lock(&g_lock);
    g_pf_rand = pfr;
    for (int i = 0; i < g_nreg && nv < 96; i++) if (g_reg[i].pf_off >= 0) { v[nv].b = g_reg[i].base; v[nv].n = g_reg[i].size; nv++; }
    pthread_mutex_unlock(&g_lock);
    for (int i = 0; i < nv; i++) madvise(v[i].b, v[i].n, pfr ? MADV_RANDOM : MADV_NORMAL);   /* a region freed meanwhile: harmless */
    return was;
}
int rt64_pf_span(const void *p, size_t n, int *fd, int64_t *foff) {
    if (g_pf_fd < 0 || !n) return 0;
    int ok = 0;
    pthread_mutex_lock(&g_lock);
    Region *r = find_locked((const uint8_t *)p);
    if (r && r->pf_off >= 0 && r->pfm < 0 && (const uint8_t *)p + n <= r->base + r->size) { *fd = g_pf_fd; *foff = r->pf_off + ((const uint8_t *)p - r->base); ok = 1; }
    pthread_mutex_unlock(&g_lock);
    return ok;
}
/* 0.1.137 (waitsamp.c): the reservation an address is in. 2: backed by the page file, 1: other, 0: none. */
int rt64_virt_area(uintptr_t a, uintptr_t *base, size_t *size, const char **name) {
    int k = 0;
    pthread_mutex_lock(&g_lock);
    Region *r = find_locked((const uint8_t *)a);
    if (r) { *base = (uintptr_t)r->base; *size = r->size; k = r->pf_off >= 0 ? 2 : 1; if (name) *name = r->name; }
    pthread_mutex_unlock(&g_lock);
    return k;
}
