/* Guest heaps (HeapCreate/HeapAlloc/...; LocalAlloc/GlobalAlloc on the process heap).
 *
 * All memory comes from mmap, never host malloc (Android's allocator may tag
 * pointers; game code expects plain canonical addresses). Each heap owns its
 * chunks, so HeapDestroy really frees them (D3DCompiler creates and destroys
 * a private heap per compile).
 *
 * Small blocks (<= 64 KB): size classes with free lists, carved from 1 MB
 * chunks that are 1 MB aligned, so a block's chunk (and its heap) is found by
 * masking the address. Big blocks: their own mapping. Every block has a
 * 16-byte header right before it (Windows heap blocks are 16-byte aligned on
 * x64). One lock per heap. */
#include "core_int.h"
#include <sys/mman.h>
#include <errno.h>

#define HEAP_NO_SERIALIZE          0x01u
#define HEAP_GENERATE_EXCEPTIONS   0x04u
#define HEAP_ZERO_MEMORY           0x08u
#define HEAP_REALLOC_IN_PLACE_ONLY 0x10u
#define ERROR_NOT_ENOUGH_MEMORY    8u
#define ERROR_INVALID_PARAMETER    87u

#define CHUNK      (1u << 20)
#define MAX_SMALL  65536u
#define NCLASS     64
#define BLK_MAGIC  0x4B4C4248u      /* "HBLK" */
#define BIG_CLASS  0xFFFFu
#define HEAP_MAGIC 0x50414548u      /* "HEAP" */

typedef struct { uint64_t size; uint16_t cls; uint16_t pad; uint32_t magic; } BlkHdr;   /* 16 bytes */
typedef struct Big { uint64_t maplen; struct Big *prev, *next; struct Heap *heap; uint8_t pad[16]; } Big;  /* 48 */
typedef struct Chunk { struct Heap *heap; struct Chunk *next; uint64_t used; uint64_t pad; } Chunk;       /* 32 */
typedef struct Free { struct Free *next; } Free;
typedef struct Heap {
    uint32_t magic, flags;
    pthread_mutex_t lock;
    Free *free[NCLASS];
    Chunk *chunks, *cur;            /* cur: chunk being carved */
    Big *bigs;
    uint64_t live;                  /* bytes handed out (stats) */
} Heap;

static uint32_t g_cls_size[NCLASS]; static int g_ncls;
static Heap *g_process_heap;
static pthread_once_t g_once = PTHREAD_ONCE_INIT;

/* ------------------------------------------------------------ raw memory */
void *rt64_mmap(size_t n) {
    void *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) { rt64_log("out of memory: mmap(%zu) failed (errno %d)", n, errno); return NULL; }
    return p;
}
void rt64_munmap(void *p, size_t n) { if (p) munmap(p, n); }
static void *mmap_aligned(size_t n, size_t align) {
    uint8_t *p = mmap(NULL, n + align, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) return NULL;
    uint8_t *a = (uint8_t *)(((uintptr_t)p + align - 1) & ~(uintptr_t)(align - 1));
    if (a > p) munmap(p, (size_t)(a - p));
    size_t tail = (size_t)((p + n + align) - (a + n));
    if (tail) munmap(a + n, tail);
    return a;
}

static void classes_init(void) {
    /* 16..128 step 16, then 4 classes per doubling up to 64 KB (block sizes include the header) */
    uint32_t s = 16;
    while (s <= 128) { g_cls_size[g_ncls++] = s; s += 16; }
    for (uint32_t base = 128; base < MAX_SMALL; base *= 2)
        for (int k = 1; k <= 4 && g_ncls < NCLASS; k++) g_cls_size[g_ncls++] = base + base / 4 * (uint32_t)k;
}
static int class_of(size_t total) {
    for (int i = 0; i < g_ncls; i++) if (g_cls_size[i] >= total) return i;
    return -1;
}

static Heap *heap_new(uint32_t flags) {
    Heap *h = rt64_mmap(sizeof(Heap));
    if (!h) return NULL;
    memset(h, 0, sizeof *h);
    h->magic = HEAP_MAGIC; h->flags = flags;
    pthread_mutexattr_t a; pthread_mutexattr_init(&a); pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&h->lock, &a);
    return h;
}
static void once(void) { classes_init(); g_process_heap = heap_new(0); }
void *rt64_process_heap(void) { pthread_once(&g_once, once); return g_process_heap; }

static Heap *as_heap(void *h) {
    pthread_once(&g_once, once);
    Heap *p = h ? (Heap *)h : g_process_heap;
    return p->magic == HEAP_MAGIC ? p : NULL;
}

static void *alloc_locked(Heap *h, size_t n, uint32_t flags) {
    size_t total = ((n ? n : 1) + sizeof(BlkHdr) + 15) & ~(size_t)15;
    int c = total <= MAX_SMALL ? class_of(total) : -1;
    BlkHdr *b;
    if (c >= 0) {
        Free *f = h->free[c];
        if (f) { h->free[c] = f->next; b = (BlkHdr *)f; if (flags & HEAP_ZERO_MEMORY) memset(b, 0, g_cls_size[c]); }
        else {
            uint32_t bs = g_cls_size[c];
            if (!h->cur || h->cur->used + bs > CHUNK) {
                Chunk *ch = mmap_aligned(CHUNK, CHUNK);
                if (!ch) return NULL;
                ch->heap = h; ch->next = h->chunks; ch->used = sizeof(Chunk) + 16;   /* first block 16-aligned after its header */
                ch->used = (ch->used + 15) & ~15ull;
                h->chunks = ch; h->cur = ch;
            }
            b = (BlkHdr *)((uint8_t *)h->cur + h->cur->used);
            h->cur->used += bs;                         /* fresh chunk memory is zero */
        }
        b->cls = (uint16_t)c;
    } else {
        size_t maplen = (sizeof(Big) + sizeof(BlkHdr) + n + 4095) & ~(size_t)4095;
        Big *g = mmap(NULL, maplen, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (g == MAP_FAILED) return NULL;
        g->maplen = maplen; g->heap = h; g->prev = NULL; g->next = h->bigs;
        if (h->bigs) h->bigs->prev = g;
        h->bigs = g;
        b = (BlkHdr *)(g + 1);
        b->cls = BIG_CLASS;
    }
    b->size = n; b->magic = BLK_MAGIC; b->pad = 0;
    h->live += n;
    return b + 1;
}
static BlkHdr *hdr_of(void *p) {
    if (!p || ((uintptr_t)p & 15)) return NULL;
    BlkHdr *b = (BlkHdr *)p - 1;
    return b->magic == BLK_MAGIC ? b : NULL;
}
static Heap *owner(BlkHdr *b) {
    if (b->cls == BIG_CLASS) return ((Big *)b - 1)->heap;
    return ((Chunk *)((uintptr_t)b & ~(uintptr_t)(CHUNK - 1)))->heap;
}
static void free_locked(Heap *h, BlkHdr *b) {
    h->live -= b->size;
    b->magic = 0;
    if (b->cls == BIG_CLASS) {
        Big *g = (Big *)b - 1;
        if (g->prev) g->prev->next = g->next; else h->bigs = g->next;
        if (g->next) g->next->prev = g->prev;
        munmap(g, g->maplen);
    } else {
        Free *f = (Free *)b; f->next = h->free[b->cls]; h->free[b->cls] = f;
    }
}

void *rt64_heap_alloc(void *heap, uint32_t flags, size_t n) {
    Heap *h = as_heap(heap);
    if (!h) { w64_set_last_error(ERROR_INVALID_PARAMETER); return NULL; }
    pthread_mutex_lock(&h->lock);
    void *p = alloc_locked(h, n, flags);
    pthread_mutex_unlock(&h->lock);
    if (!p) { rt64_log("HeapAlloc(%zu) failed: out of memory", n); w64_set_last_error(ERROR_NOT_ENOUGH_MEMORY); }
    return p;
}
void rt64_heap_free(void *heap, void *p) {
    (void)heap;
    BlkHdr *b = hdr_of(p); if (!b) return;
    Heap *h = owner(b);
    pthread_mutex_lock(&h->lock); free_locked(h, b); pthread_mutex_unlock(&h->lock);
}
size_t rt64_heap_size(void *p) { BlkHdr *b = hdr_of(p); return b ? b->size : (size_t)-1; }

/* -------------------------------------------------------------- shims */
static HANDLE k_GetProcessHeap(void) { return rt64_process_heap(); }
static HANDLE k_HeapCreate(DWORD opt, size_t init, size_t max) { (void)init; (void)max; pthread_once(&g_once, once); return heap_new(opt); }
static BOOL k_HeapDestroy(HANDLE hh) {
    Heap *h = as_heap(hh);
    if (!h || h == g_process_heap) return FALSE;
    for (Chunk *c = h->chunks, *n; c; c = n) { n = c->next; munmap(c, CHUNK); }
    for (Big *g = h->bigs, *n; g; g = n) { n = g->next; munmap(g, g->maplen); }
    pthread_mutex_destroy(&h->lock);
    h->magic = 0; munmap(h, sizeof *h);
    return TRUE;
}
static void *k_HeapAlloc(HANDLE h, DWORD flags, size_t n) { return rt64_heap_alloc(h, flags, n); }
static BOOL k_HeapFree(HANDLE h, DWORD flags, void *p) {
    (void)flags;
    if (!p) return TRUE;
    BlkHdr *b = hdr_of(p);
    if (!b) { rt64_log("HeapFree(%p): not a heap block (ignored)", p); w64_set_last_error(ERROR_INVALID_PARAMETER); return FALSE; }
    rt64_heap_free(h, p);
    return TRUE;
}
static void *k_HeapReAlloc(HANDLE hh, DWORD flags, void *p, size_t n) {
    if (!p) return rt64_heap_alloc(hh, flags, n);
    BlkHdr *b = hdr_of(p);
    if (!b) { w64_set_last_error(ERROR_INVALID_PARAMETER); return NULL; }
    Heap *h = owner(b);
    pthread_mutex_lock(&h->lock);
    size_t cap = b->cls == BIG_CLASS ? ((Big *)b - 1)->maplen - sizeof(Big) - sizeof(BlkHdr) : g_cls_size[b->cls] - sizeof(BlkHdr);
    void *r = p;
    if (n <= cap) {
        if ((flags & HEAP_ZERO_MEMORY) && n > b->size) memset((uint8_t *)p + b->size, 0, n - b->size);
        h->live += n; h->live -= b->size; b->size = n;
    } else if (flags & HEAP_REALLOC_IN_PLACE_ONLY) {
        r = NULL; w64_set_last_error(ERROR_NOT_ENOUGH_MEMORY);
    } else {
        r = alloc_locked(h, n, flags & HEAP_ZERO_MEMORY);
        if (r) { memcpy(r, p, b->size < n ? b->size : n); free_locked(h, b); }
        else w64_set_last_error(ERROR_NOT_ENOUGH_MEMORY);
    }
    pthread_mutex_unlock(&h->lock);
    return r;
}
static size_t k_HeapSize(HANDLE h, DWORD flags, const void *p) { (void)h; (void)flags; return rt64_heap_size((void *)p); }
static BOOL k_HeapValidate(HANDLE h, DWORD f, const void *p) { (void)h; (void)f; return !p || hdr_of((void *)p) != NULL; }
static size_t k_HeapCompact(HANDLE h, DWORD f) { (void)h; (void)f; return 1u << 20; }
static BOOL k_HeapLock(HANDLE h) { Heap *p = as_heap(h); if (p) pthread_mutex_lock(&p->lock); return p != NULL; }
static BOOL k_HeapUnlock(HANDLE h) { Heap *p = as_heap(h); if (p) pthread_mutex_unlock(&p->lock); return p != NULL; }
static BOOL k_HeapSetInformation(HANDLE h, int cls, void *info, size_t len) { (void)h; (void)cls; (void)info; (void)len; return TRUE; }
static BOOL k_HeapQueryInformation(HANDLE h, int cls, void *info, size_t len, size_t *ret) {
    (void)h;
    if (cls == 0 && info && len >= 4) { *(uint32_t *)info = 2; if (ret) *ret = 4; return TRUE; }   /* HeapCompatibilityInformation: LFH */
    w64_set_last_error(ERROR_INVALID_PARAMETER); return FALSE;
}
static BOOL k_HeapWalk(HANDLE h, void *e) { (void)h; (void)e; w64_set_last_error(ERROR_NO_MORE_ITEMS); return FALSE; }
static DWORD k_GetProcessHeaps(DWORD n, HANDLE *out) { if (n && out) out[0] = rt64_process_heap(); return 1; }

/* Local/Global: fixed blocks on the process heap (no movable memory) */
#define LMEM_ZEROINIT 0x40u
static void *k_LocalAlloc(DWORD f, size_t n) { return rt64_heap_alloc(NULL, (f & LMEM_ZEROINIT) ? HEAP_ZERO_MEMORY : 0, n); }
static void *k_LocalFree(void *p) { if (p && !hdr_of(p)) return p; rt64_heap_free(NULL, p); return NULL; }
static void *k_LocalReAlloc(void *p, size_t n, DWORD f) { return k_HeapReAlloc(NULL, (f & LMEM_ZEROINIT) ? HEAP_ZERO_MEMORY : 0, p, n); }
static size_t k_LocalSize(void *p) { size_t s = rt64_heap_size(p); return s == (size_t)-1 ? 0 : s; }
static void *k_LocalLock(void *p) { return p; }
static BOOL k_LocalUnlock(void *p) { (void)p; return FALSE; }

const W64Shim rt64_heap_shims[] = {
#define S(n) { "KERNEL32.dll", #n, (W64Fn)k_##n }
    S(GetProcessHeap), S(HeapCreate), S(HeapDestroy), S(HeapAlloc), S(HeapFree), S(HeapReAlloc), S(HeapSize),
    S(HeapValidate), S(HeapCompact), S(HeapLock), S(HeapUnlock), S(HeapSetInformation), S(HeapQueryInformation),
    S(HeapWalk), S(GetProcessHeaps),
    S(LocalAlloc), S(LocalFree), S(LocalReAlloc), S(LocalSize), S(LocalLock), S(LocalUnlock),
    { "KERNEL32.dll", "GlobalAlloc", (W64Fn)k_LocalAlloc }, { "KERNEL32.dll", "GlobalFree", (W64Fn)k_LocalFree },
    { "KERNEL32.dll", "GlobalReAlloc", (W64Fn)k_LocalReAlloc }, { "KERNEL32.dll", "GlobalSize", (W64Fn)k_LocalSize },
    { "KERNEL32.dll", "GlobalLock", (W64Fn)k_LocalLock }, { "KERNEL32.dll", "GlobalUnlock", (W64Fn)k_LocalUnlock },
    /* ntdll names some code uses directly */
    { "ntdll.dll", "RtlAllocateHeap", (W64Fn)k_HeapAlloc }, { "ntdll.dll", "RtlFreeHeap", (W64Fn)k_HeapFree },
    { "ntdll.dll", "RtlReAllocateHeap", (W64Fn)k_HeapReAlloc }, { "ntdll.dll", "RtlSizeHeap", (W64Fn)k_HeapSize },
#undef S
    { NULL, NULL, NULL }
};
