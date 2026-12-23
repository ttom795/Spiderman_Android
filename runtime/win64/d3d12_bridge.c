/* D3D12 through vkd3d-proton (D3D12 on Vulkan).
 *
 * The game's renderer is D3D12-only. vkd3d-proton (tools/vkd3d) is loaded at the first D3D12 call
 * and the game holds its objects directly. Calls into them reach the runtime as calls to
 * vkd3d-proton function addresses; every vtable that reaches the game is registered here, slot by
 * slot, with the generated converter for that method (d3d12_thunks.c), and rt_call runs it.
 *
 * Presentation: the game asks DXGI (dxvk) for a swapchain on its D3D12 queue. That request comes
 * here (d3d11_bridge.c), and the swapchain is vkd3d-proton's own (IDXGIVkSwapChain, made by the
 * queue's IDXGIVkSwapChainFactory) behind a small IDXGISwapChain4 of ours.
 *
 * Vulkan: the same loader as the rest of the port (the driver from the game folder's zip goes through
 * adrenotools, once per process): rt64_vk_gipa(). */
#define INITGUID              /* the IIDs used here are defined in this file */
#include "d3d12_br.h"
#include <time.h>
#include <errno.h>
#include "d3d12_ifaces.h"
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#if __has_include(<SDL.h>)
#include <SDL.h>
#include <SDL_syswm.h>
#include <SDL_vulkan.h>
#else
#include <SDL2/SDL.h>
#include <SDL2/SDL_syswm.h>
#include <SDL2/SDL_vulkan.h>
#endif
#ifdef __ANDROID__
#include <vulkan/vulkan_android.h>
#include <adrenotools/driver.h>
#endif

void w64_log(const char *fmt, ...);
#define LOG(...) w64_log(__VA_ARGS__)

/* ------------------------------------------------------------ method registry */
#define MAP_BITS 16
#define MAP_SIZE (1u << MAP_BITS)
static _Atomic(uint64_t) g_key[MAP_SIZE];
static Br12Conv g_val[MAP_SIZE];
static _Atomic(uint64_t) g_vt_key[4096];          /* vtable ^ (interface << 48): already registered */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned g_count;

static inline unsigned hash64(uint64_t k, unsigned bits) { k ^= k >> 33; k *= 0xff51afd7ed558ccdull; k ^= k >> 33; return (unsigned)k & ((1u << bits) - 1); }

static void map_put(uint64_t fn, Br12Conv conv) {
    for (unsigned i = hash64(fn, MAP_BITS), n = 0; n < MAP_SIZE; i = (i + 1) & (MAP_SIZE - 1), n++) {
        uint64_t k = atomic_load_explicit(&g_key[i], memory_order_acquire);
        if (k == fn) return;                                   /* first registration wins */
        if (!k) { g_val[i] = conv; atomic_store_explicit(&g_key[i], fn, memory_order_release); g_count++; return; }
    }
    LOG("d3d12: method table full");
}
static Br12Conv map_get(uint64_t fn) {
    for (unsigned i = hash64(fn, MAP_BITS), n = 0; n < MAP_SIZE; i = (i + 1) & (MAP_SIZE - 1), n++) {
        uint64_t k = atomic_load_explicit(&g_key[i], memory_order_acquire);
        if (k == fn) return g_val[i];
        if (!k) return NULL;
    }
    return NULL;
}

void br12_register(void *obj, int iface) {
    if (!obj || iface < 0 || iface >= br12_niface) return;
    void **vt = *(void ***)obj;
    uint64_t vk = (uint64_t)(uintptr_t)vt ^ ((uint64_t)(iface + 1) << 48);
    unsigned h = hash64(vk, 12);
    for (unsigned n = 0; n < 4096; h = (h + 1) & 4095, n++) {
        uint64_t k = atomic_load_explicit(&g_vt_key[h], memory_order_acquire);
        if (k == vk) return;
        if (!k) break;
    }
    pthread_mutex_lock(&g_lock);
    const Br12Iface *bi = &br12_ifaces[iface];
    for (int s = 0; s < bi->nslots; s++) if (vt[s]) map_put((uint64_t)(uintptr_t)vt[s], bi->conv[s]);
    for (unsigned n = 0, i = hash64(vk, 12); n < 4096; i = (i + 1) & 4095, n++) {
        uint64_t k = atomic_load_explicit(&g_vt_key[i], memory_order_relaxed);
        if (k == vk) break;
        if (!k) { atomic_store_explicit(&g_vt_key[i], vk, memory_order_release); break; }
    }
    pthread_mutex_unlock(&g_lock);
}

static const GUID IID_IDXGISwapChain4_ID = { 0x3d585d5a, 0xbd4a, 0x489e, { 0xb1, 0xf4, 0x3d, 0xbc, 0xb6, 0x45, 0x2f, 0xfb } };
void br12_register_iid(void *obj, const GUID *iid) {
    if (!obj) return;
    if (iid && !memcmp(iid, &IID_IDXGISwapChain4_ID, sizeof *iid)) return;   /* our swapchain: registered when made */
    for (int i = 0; iid && i < br12_niface; i++)
        if (!memcmp(br12_ifaces[i].iid, iid, sizeof *iid)) { br12_register(obj, i); return; }
    if (iid) LOG("d3d12: object %p asked for unknown interface %08x-%04x-%04x", obj, (unsigned)iid->Data1, iid->Data2, iid->Data3);
}

void br12_mem_report(const char *why);
void rt64_log_guest_stack(const char *why);
void br12_failed(const char *method, HRESULT hr, const void *desc) {
    static _Atomic unsigned total;
    if (hr == DXGI_ERROR_NOT_FOUND || hr == E_NOINTERFACE) {
        if (strstr(method, "QueryInterface") || strstr(method, "GetPrivateData")) return;   /* normal probing */
    }
    unsigned n = atomic_fetch_add(&total, 1);              /* counted after the probing filter */
    if (n >= 200) return;                                  /* enough to see the pattern */
    if (strstr(method, "Heap") || strstr(method, "Resource")) br12_mem_report("at the failure");
    if (desc) {
        const uint32_t *d = desc;
        LOG("d3d12: %s failed %#x (desc %08x %08x %08x %08x %08x %08x)", method, (unsigned)hr, d[0], d[1], d[2], d[3], d[4], d[5]);
    } else LOG("d3d12: %s failed %#x", method, (unsigned)hr);
}

/* GPU memory the game has asked for: heaps and committed resources (created, not
   minus released; an upper bound), logged as it grows so a phone log shows where it goes. */
/* 0.1.116 true texture sizes: sizes asked (full / told), calls changed, placements into real heaps made separate */
static _Atomic unsigned long long g_ai_full, g_ai_told; static _Atomic unsigned g_ai_n, g_ai_realheap;
static __thread int t_mem_counted;   /* tex_create counted it already: br12_mem_committed skips it once */
static _Atomic uint64_t g_mem_heaps, g_mem_committed, g_mem_logged, g_mem_cbuf, g_mem_ctex, g_mem_crt;
static _Atomic unsigned g_n_heaps, g_n_committed, g_n_pool16;
static int new_hooks_on(void) { static int v = -1; if (v < 0) { const char *e = getenv("RT64_NEW_HOOKS"); v = !(e && *e == '0'); } return v; }   /* 0.1.78: on again (GetDesc1 fixed) */
static _Atomic unsigned g_pack_rej[3];   /* tex_pack refusals: refused desc, alignment above 4 KB, 64 KB or more */
static _Atomic unsigned g_new_api[2];   /* calls of CreateCommittedResource1/2 and CreatePlacedResource1 */
static _Atomic unsigned g_ct_why[6]; static _Atomic uint64_t g_ct_why_mb[6];   /* committed textures that bypassed tex_create, by reason */
static _Atomic uint64_t g_mem_pool16;   /* 16 MB "flags 0" pool pages: the texture streamer's (0x1419A9B6C) */
uint64_t br12_mem_total(void) { return g_mem_heaps + g_mem_committed; }
uint64_t br12_vk_live(void);   /* below: live Vulkan memory (goes down when the game frees) */
void br12_mem_report(const char *why) {
    LOG("d3d12: GPU memory %s: heaps %u = %llu MB, committed resources %u = %llu MB (buffers %llu, textures %llu, render targets %llu), total %llu MB; of the heaps, 16 MB texture pool pages %u = %llu MB", why,
        g_n_heaps, (unsigned long long)(g_mem_heaps >> 20), g_n_committed, (unsigned long long)(g_mem_committed >> 20),
        (unsigned long long)(g_mem_cbuf >> 20), (unsigned long long)(g_mem_ctex >> 20), (unsigned long long)(g_mem_crt >> 20),
        (unsigned long long)((g_mem_heaps + g_mem_committed) >> 20), g_n_pool16, (unsigned long long)(g_mem_pool16 >> 20));
    void br12_placed_report(void); br12_placed_report();
    void br12_vk_report(void); br12_vk_report();   /* 0.1.61: what Vulkan really holds (sizes, dedicated or pooled) */
}
static void mem_grew(uint64_t size, const char *kind, unsigned type) {
    uint64_t total = g_mem_heaps + g_mem_committed;
    if (size >= (64u << 20)) LOG("d3d12: %s %llu MB (heap type %u), total now %llu MB", kind,
                                 (unsigned long long)(size >> 20), type, (unsigned long long)(total >> 20));
    uint64_t last = g_mem_logged;
    if (total >= last + (256ull << 20) && atomic_compare_exchange_strong(&g_mem_logged, &last, total))
        br12_mem_report("so far");
}
void br12_mem_heap(const D3D12_HEAP_DESC *d, uint64_t ret) {
    if (!d) return;
    g_mem_heaps += d->SizeInBytes; g_n_heaps++;
    if (d->SizeInBytes == (16u << 20) && d->Flags == 0) { g_mem_pool16 += d->SizeInBytes; g_n_pool16++; }
    mem_grew(d->SizeInBytes, "heap", d->Properties.Type);
    if (d->SizeInBytes >= (64u << 20))
        LOG("d3d12:   (flags %#x, cpu page %u, pool %u, called from %#llx)", (unsigned)d->Flags,
            (unsigned)d->Properties.CPUPageProperty, (unsigned)d->Properties.MemoryPoolPreference, (unsigned long long)ret);
    /* 0.1.40: the world keeps adding 16 MB "flags 0" heaps (from 0x1418c90ce, a generic pool's grow
     * path f_1418C4BD0) until Android kills the game. Which pool? The guest call chain of the first
     * three, once. */
    static int traced;
    if (d->SizeInBytes == (16u << 20) && d->Flags == 0 && traced < 3) { traced++; rt64_log_guest_stack("16 MB pool page"); }
}
void br12_mem_committed(void *device, const D3D12_HEAP_PROPERTIES *props, const void *desc) {
    if (t_mem_counted) { t_mem_counted = 0; return; }
    if (!device || !desc) return;
    ID3D12Device *dev = device;
    D3D12_RESOURCE_ALLOCATION_INFO info = {0};
    dev->lpVtbl->GetResourceAllocationInfo(dev, &info, 0, 1, (const D3D12_RESOURCE_DESC *)desc);
    if (info.SizeInBytes == UINT64_MAX) return;
    g_mem_committed += info.SizeInBytes; g_n_committed++;
    /* which kind (0.1.41): the world adds thousands of committed resources; buffers or textures? */
    const D3D12_RESOURCE_DESC *rd = desc;
    if (rd->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) g_mem_cbuf += info.SizeInBytes;
    else if (rd->Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) g_mem_crt += info.SizeInBytes;
    else {
        g_mem_ctex += info.SizeInBytes;
        /* 0.1.75: committed textures that did not go through the downscaler (tex_create counts its own): why */
        int k = rd->Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ? 0 : rd->SampleDesc.Count > 1 ? 1
              : (rd->Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ? 2 : (rd->Flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS) ? 3
              : props && props->Type != D3D12_HEAP_TYPE_DEFAULT ? 4 : 5;
        g_ct_why[k]++; g_ct_why_mb[k] += info.SizeInBytes;
    }
    mem_grew(info.SizeInBytes, "committed resource", props ? props->Type : 0);
}

/* ---- 0.1.70 (user 20:33): who owns the big GPU pools ----
 * Every heap over 16 MB and every committed buffer of 16 MB or more: its guest call stack at creation,
 * and the name the game gives it (ID3D12Object::SetName), so the pools can be traced to the game's
 * allocators and cut. The 16 MB pool pages are only named (their stack is logged by br12_mem_heap). */
typedef struct { uintptr_t obj; uint64_t size; int kind; int named; } Big2;
#define BIG2_N 512
static Big2 g_big2[BIG2_N]; static int g_nbig2; static pthread_mutex_t g_big2_mu = PTHREAD_MUTEX_INITIALIZER;
static void big2_add(void *obj, uint64_t size, int kind, const char *what) {
    pthread_mutex_lock(&g_big2_mu);
    if (g_nbig2 < BIG2_N) { g_big2[g_nbig2].obj = (uintptr_t)obj; g_big2[g_nbig2].size = size; g_big2[g_nbig2].kind = kind; g_big2[g_nbig2].named = 0; g_nbig2++; }
    pthread_mutex_unlock(&g_big2_mu);
    if (what) {
        char why[160]; snprintf(why, sizeof why, "big GPU pool: %s %llu MB at %p", what, (unsigned long long)(size >> 20), obj);
        rt64_log_guest_stack(why);
    }
}
void br12_big_heap(void *heap, const D3D12_HEAP_DESC *d) {
    if (!heap || !d || d->SizeInBytes < (16u << 20)) return;
    char what[96]; snprintf(what, sizeof what, "heap (type %u, flags %#x)", (unsigned)d->Properties.Type, (unsigned)d->Flags);
    big2_add(heap, d->SizeInBytes, 0, d->SizeInBytes > (16u << 20) ? what : NULL);
}
void br12_big_res(void *res, const void *desc) {
    const D3D12_RESOURCE_DESC *d = desc;
    if (!res || !d || d->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || d->Width < (16u << 20)) return;
    big2_add(res, d->Width, 1, "committed buffer");
}
void br12_named(void *obj, const WCHAR *name) {
    if (!obj || !name || !g_nbig2) return;
    pthread_mutex_lock(&g_big2_mu);
    Big2 *b = NULL;
    for (int i = 0; i < g_nbig2; i++) if (g_big2[i].obj == (uintptr_t)obj) { b = &g_big2[i]; break; }
    int first = b && !b->named; if (b) b->named = 1;
    uint64_t size = b ? b->size : 0; int kind = b ? b->kind : 0;
    pthread_mutex_unlock(&g_big2_mu);
    if (!first) return;
    char n[128]; int k = 0;
    for (const uint16_t *w = (const uint16_t *)name; *w && k < (int)sizeof n - 1; w++) n[k++] = *w < 128 ? (char)*w : '?';
    n[k] = 0;
    LOG("d3d12: big GPU pool %p (%s, %llu MB) is named \"%s\"", obj, kind ? "committed buffer" : "heap", (unsigned long long)(size >> 20), n);
}
/* rt_call: a call to a registered vkd3d-proton (or swapchain) method. */
/* 0.1.80: on the game's render thread, time spent inside each D3D12 method (vkd3d + driver), per 20 s */
#define RC_N 48
static struct { void *conv; uint64_t ns; unsigned n; } g_rc[RC_N]; static int g_nrc; static uint64_t g_rc_total;
static pthread_mutex_t g_rc_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t rc_now(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec; }
void br12_render_calls_report(void) {
    pthread_mutex_lock(&g_rc_mu);
    int n = g_nrc; typeof(g_rc[0]) c[RC_N]; memcpy(c, g_rc, sizeof c); uint64_t tot = g_rc_total;
    g_nrc = 0; g_rc_total = 0;
    pthread_mutex_unlock(&g_rc_mu);
    if (!tot) return;
    for (int i = 0; i < n; i++) for (int j = i + 1; j < n; j++) if (c[j].ns > c[i].ns) { typeof(c[0]) t = c[i]; c[i] = c[j]; c[j] = t; }
    Dl_info di; uintptr_t base = dladdr((void *)br12_render_calls_report, &di) ? (uintptr_t)di.dli_fbase : 0;
    char line[700]; int o = snprintf(line, sizeof line, "render thread: %.1f s inside D3D12 calls;", tot / 1e9);
    for (int i = 0; i < n && i < 6 && o < (int)sizeof line - 60; i++)
        o += snprintf(line + o, sizeof line - o, " libmain+%#lx %.2f s x%u;", (unsigned long)((uintptr_t)c[i].conv - base), c[i].ns / 1e9, c[i].n);
    LOG("%s", line);
}
int br12_try_call(CPU *c, uint64_t target) {
    Br12Conv conv = map_get(target);
    if (!conv) return 0;
    br12_gt_method((void *)conv);                     /* calls by method, only with the GPU timer on */
    extern int rt64_is_render(void);
    /* 0.1.139: only every 16th call is timed (and counted 16 times). The render thread makes ~33,000 D3D12 calls a
     * second (0.1.138 log: ~660k per 20 s); two clock reads plus a lock on each cost ~1 s of its CPU per 20 s on
     * this phone, where the clock is read through the kernel (the 0.1.135 profile: clock_gettime 6-10% of all
     * CPU samples). The per-method report keeps its meaning. */
    static __thread unsigned t_rcn;
    if (!rt64_is_render() || (++t_rcn & 15)) { conv(c, (void *)(uintptr_t)target); return 1; }
    uint64_t t0 = rc_now();
    conv(c, (void *)(uintptr_t)target);
    uint64_t dt = (rc_now() - t0) * 16;
    pthread_mutex_lock(&g_rc_mu);
    g_rc_total += dt;
    int k = 0; while (k < g_nrc && g_rc[k].conv != (void *)conv) k++;
    if (k == g_nrc && g_nrc < RC_N) { g_rc[k].conv = (void *)conv; g_rc[k].ns = 0; g_rc[k].n = 0; g_nrc++; }
    if (k < g_nrc) { g_rc[k].ns += dt; g_rc[k].n += 16; }
    pthread_mutex_unlock(&g_rc_mu);
    return 1;
}
/* A D3D12 object (anything whose QueryInterface the registry knows): for the DXGI swapchain path. */
int br12_is_object(void *obj) {
    if (!obj) return 0;
    void **vt = *(void ***)obj;
    return vt && map_get((uint64_t)(uintptr_t)vt[0]) != NULL;
}

/* ------------------------------------------------------------ Vulkan loader */
static PFN_vkGetInstanceProcAddr g_gipa, g_driver_gipa;
static PFN_vkEnumerateInstanceVersion g_eiv;
static pthread_once_t g_gipa_once = PTHREAD_ONCE_INIT;
/* Some packaged drivers (Qualcomm builds) do not return vkEnumerateInstanceVersion from
 * vkGetInstanceProcAddr(NULL, ...); vkd3d-proton and dxvk would then take the instance as 1.0.
 * StartActivity has already checked the driver does 1.3 (vkcheck.c), so stand in with that. */
static VkResult VKAPI_CALL eiv_fallback(uint32_t *v) { if (v) *v = VK_API_VERSION_1_3; return VK_SUCCESS; }
/* GPU memory accounting: every vkAllocateMemory/vkFreeMemory of vkd3d-proton (and dxvk) goes
 * through these, so the log can say what is live and in which sizes. The kernel's figure (kgsl)
 * was ~300 MB above what the game's heaps and resources add up to. */
static PFN_vkAllocateMemory g_real_alloc;
static PFN_vkFreeMemory g_real_free;
static PFN_vkGetDeviceProcAddr g_real_gdpa;
static pthread_mutex_t g_vkmem_lock = PTHREAD_MUTEX_INITIALIZER;
#define VKMEM_SLOTS 65536
static struct { uint64_t mem, size; uint8_t cls; } g_vkmem[VKMEM_SLOTS];
static uint64_t g_vk_live, g_vk_cls_bytes[5], g_vk_peak; static unsigned g_vk_cls_n[5], g_vk_dedicated_n; static uint64_t g_vk_dedicated_bytes;
static int vk_cls(uint64_t sz) { return sz < (256u << 10) ? 0 : sz < (1u << 20) ? 1 : sz < (16u << 20) ? 2 : sz < (64u << 20) ? 3 : 4; }
static VkResult VKAPI_CALL vk_alloc_wrap(VkDevice d, const VkMemoryAllocateInfo *ai, const VkAllocationCallbacks *cb, VkDeviceMemory *out) {
    VkResult r = g_real_alloc(d, ai, cb, out);
    if (r != VK_SUCCESS || !ai || !out) {
        if (ai) LOG("vulkan: vkAllocateMemory %llu KB (type %u) -> %d", (unsigned long long)(ai->allocationSize >> 10), ai->memoryTypeIndex, (int)r);
        return r;
    }
    int dedicated = 0;
    for (const VkBaseInStructure *n = ai->pNext; n; n = n->pNext)
        if (n->sType == VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO) dedicated = 1;
    uint64_t key = (uint64_t)(uintptr_t)*out, sz = ai->allocationSize; int c = vk_cls(sz);
    pthread_mutex_lock(&g_vkmem_lock);
    for (unsigned i = (unsigned)(key * 0x9E3779B97F4A7C15ull >> 48), k = 0; k < VKMEM_SLOTS; k++, i = (i + 1) & (VKMEM_SLOTS - 1))
        if (!g_vkmem[i].mem) { g_vkmem[i].mem = key; g_vkmem[i].size = sz; g_vkmem[i].cls = (uint8_t)(c | (dedicated << 4)); break; }
    g_vk_live += sz; g_vk_cls_bytes[c] += sz; g_vk_cls_n[c]++;
    if (dedicated) { g_vk_dedicated_bytes += sz; g_vk_dedicated_n++; }
    if (g_vk_live > g_vk_peak) g_vk_peak = g_vk_live;
    uint64_t live = g_vk_live;
    pthread_mutex_unlock(&g_vkmem_lock);
    if (sz >= (64u << 20)) LOG("vulkan: allocation %llu MB (memory type %u%s), live now %llu MB", (unsigned long long)(sz >> 20),
                              ai->memoryTypeIndex, dedicated ? ", dedicated" : "", (unsigned long long)(live >> 20));
    return r;
}
static void VKAPI_CALL vk_free_wrap(VkDevice d, VkDeviceMemory m, const VkAllocationCallbacks *cb) {
    uint64_t key = (uint64_t)(uintptr_t)m, freed = 0;
    if (key) {
        pthread_mutex_lock(&g_vkmem_lock);
        for (unsigned i = (unsigned)(key * 0x9E3779B97F4A7C15ull >> 48), k = 0; k < VKMEM_SLOTS; k++, i = (i + 1) & (VKMEM_SLOTS - 1)) {
            if (!g_vkmem[i].mem) break;
            if (g_vkmem[i].mem == key) {
                int c = g_vkmem[i].cls & 15;
                freed = g_vkmem[i].size;
                g_vk_live -= g_vkmem[i].size; g_vk_cls_bytes[c] -= g_vkmem[i].size; g_vk_cls_n[c]--;
                if (g_vkmem[i].cls & 16) { g_vk_dedicated_bytes -= g_vkmem[i].size; g_vk_dedicated_n--; }
                /* delete with backward shift so lookups stay correct */
                unsigned j = i;
                for (;;) {
                    g_vkmem[j].mem = 0;
                    unsigned n = j;
                    for (;;) {
                        n = (n + 1) & (VKMEM_SLOTS - 1);
                        if (!g_vkmem[n].mem) goto done;
                        unsigned h = (unsigned)(g_vkmem[n].mem * 0x9E3779B97F4A7C15ull >> 48);
                        if (((n - h) & (VKMEM_SLOTS - 1)) >= ((n - j) & (VKMEM_SLOTS - 1))) break;
                    }
                    g_vkmem[j] = g_vkmem[n]; j = n;
                }
                done: break;
            }
        }
        uint64_t live = g_vk_live;
        pthread_mutex_unlock(&g_vkmem_lock);
        if (freed >= (8u << 20)) LOG("vulkan: freed %llu MB, live now %llu MB", (unsigned long long)(freed >> 20), (unsigned long long)(live >> 20));
    }
    g_real_free(d, m, cb);
}
uint64_t br12_vk_live(void) { pthread_mutex_lock(&g_vkmem_lock); uint64_t v = g_vk_live; pthread_mutex_unlock(&g_vkmem_lock); return v; }
/* One line for the memory log: live Vulkan memory and its size classes. */
void br12_vk_report(void) {
    if (!g_real_alloc) return;
    pthread_mutex_lock(&g_vkmem_lock);
    uint64_t live = g_vk_live, peak = g_vk_peak, b[5], db = g_vk_dedicated_bytes; unsigned n[5], dn = g_vk_dedicated_n;
    for (int i = 0; i < 5; i++) { b[i] = g_vk_cls_bytes[i]; n[i] = g_vk_cls_n[i]; }
    pthread_mutex_unlock(&g_vkmem_lock);
    LOG("memory: Vulkan allocations live %llu MB (peak %llu): <256K %u = %llu MB, <1M %u = %llu MB, <16M %u = %llu MB, <64M %u = %llu MB, >=64M %u = %llu MB; dedicated %u = %llu MB",
             (unsigned long long)(live >> 20), (unsigned long long)(peak >> 20), n[0], (unsigned long long)(b[0] >> 20), n[1], (unsigned long long)(b[1] >> 20),
             n[2], (unsigned long long)(b[2] >> 20), n[3], (unsigned long long)(b[3] >> 20), n[4], (unsigned long long)(b[4] >> 20), dn, (unsigned long long)(db >> 20));
}

/* Turnip's heap limit, second way (0.1.43's sysconf redirect found no import to patch in this
   driver): after the driver lists its GPU, find the heap size it computed (1/2 of RAM on phones
   with <= 4 GB, e.g. 1811 MB) stored in its physical-device object and raise it to 2048 MB. The
   driver checks every allocation against that stored size (tu_add_to_heap). Only the exact value
   is replaced, within the object's mapping. RT64_GPU_HEAP_MB (512..2048) picks another size. */
static PFN_vkEnumeratePhysicalDevices g_real_epd;
static void heap_raise(VkInstance inst, VkPhysicalDevice pd) {
    PFN_vkGetPhysicalDeviceMemoryProperties gmp = (PFN_vkGetPhysicalDeviceMemoryProperties)g_driver_gipa(inst, "vkGetPhysicalDeviceMemoryProperties");
    if (!gmp || !pd) return;
    VkPhysicalDeviceMemoryProperties mp; memset(&mp, 0, sizeof mp); gmp(pd, &mp);
    if (!mp.memoryHeapCount) return;
    uint64_t cur = mp.memoryHeaps[0].size, want = 2048ull << 20;
    const char *e = getenv("RT64_GPU_HEAP_MB");
    if (e && atol(e) >= 512 && atol(e) <= 2048) want = (uint64_t)atol(e) << 20;
    if (cur >= want) return;
    /* the mapping holding the object bounds the scan */
    uintptr_t a = (uintptr_t)pd, lo = 0, hi = 0;
    FILE *m = fopen("/proc/self/maps", "r"); char line[512];
    if (m) { while (fgets(line, sizeof line, m)) { unsigned long s0, s1; if (sscanf(line, "%lx-%lx", &s0, &s1) == 2 && a >= s0 && a < s1) { lo = s0; hi = s1; break; } } fclose(m); }
    if (!hi) { LOG("vulkan: GPU heap: device object not found in memory; left at %llu MB", (unsigned long long)(cur >> 20)); return; }
    uintptr_t end = a + 65536; if (end > hi) end = hi;
    int n = 0;
    for (uint64_t *q = (uint64_t *)(a & ~7ul); (uintptr_t)(q + 1) <= end; q++) if (*q == cur) { *q = want; n++; }
    (void)lo;
    memset(&mp, 0, sizeof mp); gmp(pd, &mp);
    LOG("vulkan: GPU heap %llu MB -> %llu MB (%d stored copies changed; driver now reports %llu MB)",
        (unsigned long long)(cur >> 20), (unsigned long long)(want >> 20), n, (unsigned long long)(mp.memoryHeaps[0].size >> 20));
}
static VkResult VKAPI_CALL epd_wrap(VkInstance inst, uint32_t *count, VkPhysicalDevice *pds) {
    VkResult r = g_real_epd(inst, count, pds);
    if (pds && count && (r == VK_SUCCESS || r == VK_INCOMPLETE))
        for (uint32_t i = 0; i < *count; i++) heap_raise(inst, pds[i]);
    return r;
}
static PFN_vkVoidFunction vk_hook(const char *name, PFN_vkVoidFunction f) {
    if (!f || !name) return f;
    if (!strcmp(name, "vkEnumeratePhysicalDevices") && g_driver_gipa) { if (!g_real_epd) g_real_epd = (PFN_vkEnumeratePhysicalDevices)f; return (PFN_vkVoidFunction)epd_wrap; }
    if (!strcmp(name, "vkAllocateMemory")) { if (!g_real_alloc) g_real_alloc = (PFN_vkAllocateMemory)f; return (PFN_vkVoidFunction)vk_alloc_wrap; }
    if (!strcmp(name, "vkFreeMemory")) { if (!g_real_free) g_real_free = (PFN_vkFreeMemory)f; return (PFN_vkVoidFunction)vk_free_wrap; }
    return f;
}
static PFN_vkVoidFunction VKAPI_CALL gdpa_wrap(VkDevice d, const char *name) {
    return vk_hook(name, g_real_gdpa(d, name));
}
static PFN_vkVoidFunction VKAPI_CALL gipa_wrap(VkInstance inst, const char *name) {
    PFN_vkVoidFunction f = g_driver_gipa(inst, name);
    if (!f && !inst && name && !strcmp(name, "vkEnumerateInstanceVersion")) return (PFN_vkVoidFunction)g_eiv;
    if (f && name && !strcmp(name, "vkGetDeviceProcAddr")) {
        if (!g_real_gdpa) g_real_gdpa = (PFN_vkGetDeviceProcAddr)f;
        return (PFN_vkVoidFunction)gdpa_wrap;
    }
    return vk_hook(name, f);
}
static void gipa_adopt(void *h, PFN_vkGetInstanceProcAddr gipa) {
    g_driver_gipa = gipa;
    g_gipa = gipa_wrap;                                   /* always: it also counts GPU memory */
    if (gipa(NULL, "vkEnumerateInstanceVersion")) return;
    g_eiv = (PFN_vkEnumerateInstanceVersion)dlsym(h, "vkEnumerateInstanceVersion");
    LOG("vulkan: the driver does not return vkEnumerateInstanceVersion; %s", g_eiv ? "using its export" : "taking 1.3 (checked at start-up)");
    if (!g_eiv) g_eiv = eiv_fallback;
}

static void gipa_init(void) {
#ifdef __ANDROID__
    const char *dir = getenv("LB_DRIVER_DIR"), *lib = getenv("LB_DRIVER_LIB"), *hook = getenv("LB_HOOK_DIR"), *tmp = getenv("LB_DRIVER_TMP");
    if (dir && *dir && lib && *lib && hook && *hook) {
        void *h = adrenotools_open_libvulkan(RTLD_NOW, ADRENOTOOLS_DRIVER_CUSTOM, tmp, hook, dir, lib, NULL, NULL);
        PFN_vkGetInstanceProcAddr gp = NULL;
        if (h && ((gp = (PFN_vkGetInstanceProcAddr)dlsym(h, "vkGetInstanceProcAddr")) ||
                  (gp = (PFN_vkGetInstanceProcAddr)dlsym(h, "vk_icdGetInstanceProcAddr")))) {
            LOG("vulkan: custom driver %s%s", dir, lib); gipa_adopt(h, gp); return;
        }
        LOG("vulkan: could not load the custom driver %s%s, using the system driver", dir, lib);
    }
    void *h = dlopen("libvulkan.so", RTLD_NOW);
#else
    void *h = dlopen("libvulkan.so.1", RTLD_NOW);
#endif
    PFN_vkGetInstanceProcAddr gp = h ? (PFN_vkGetInstanceProcAddr)dlsym(h, "vkGetInstanceProcAddr") : NULL;
    if (gp) gipa_adopt(h, gp);
    LOG("vulkan: system driver%s", g_gipa ? "" : " (not found)");
}
/* One Vulkan driver per process, shared by DXGI (dxvk) and D3D12 (vkd3d-proton). */
__attribute__((visibility("default"))) PFN_vkGetInstanceProcAddr rt64_vk_gipa(void) {
    pthread_once(&g_gipa_once, gipa_init);
    return g_gipa;
}

/* ------------------------------------------------------------ vkd3d-proton */
typedef HRESULT (*PFN_CreateDevice)(IUnknown *, D3D_FEATURE_LEVEL, REFIID, void **);
typedef HRESULT (*PFN_SerializeRS)(const D3D12_ROOT_SIGNATURE_DESC *, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob **, ID3DBlob **);
typedef HRESULT (*PFN_SerializeVRS)(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC *, ID3DBlob **, ID3DBlob **);
typedef HRESULT (*PFN_Deser)(const void *, SIZE_T, REFIID, void **);
typedef HRESULT (*PFN_GetInterface)(REFCLSID, REFIID, void **);
static struct {
    int ok;
    PFN_CreateDevice create_device;
    PFN_SerializeRS serialize_rs;
    PFN_SerializeVRS serialize_vrs;
    PFN_Deser deser, vdeser;
    PFN_GetInterface get_interface;
} V;
static pthread_once_t g_vkd3d_once = PTHREAD_ONCE_INIT;
const void *rt64_vkd3d_sync_ops(void);

static void *open_lib(const char *name) {
    const char *dir = getenv("RT64_VKD3D_DIR");             /* host runs: the x86-64 build */
    char p[1024];
    if (dir && *dir) { snprintf(p, sizeof p, "%s/%s", dir, name); void *h = dlopen(p, RTLD_NOW | RTLD_GLOBAL); if (h) return h; }
    return dlopen(name, RTLD_NOW | RTLD_GLOBAL);
}
static void vkd3d_init(void) {
    void *core = open_lib("libvkd3d-proton-d3d12core.so");
    if (!core) { LOG("d3d12: cannot load libvkd3d-proton-d3d12core.so (%s)", dlerror()); return; }
    void (*setup)(PFN_vkGetInstanceProcAddr, const void *) = (void (*)(PFN_vkGetInstanceProcAddr, const void *))dlsym(core, "vkd3d_port_setup");
    if (!setup) { LOG("d3d12: vkd3d-proton without the port patch (no vkd3d_port_setup)"); return; }
    setup(rt64_vk_gipa(), rt64_vkd3d_sync_ops());
    void *d = open_lib("libvkd3d-proton-d3d12.so");
    if (!d) { LOG("d3d12: cannot load libvkd3d-proton-d3d12.so (%s)", dlerror()); return; }
    V.create_device = (PFN_CreateDevice)dlsym(d, "D3D12CreateDevice");
    V.serialize_rs = (PFN_SerializeRS)dlsym(d, "D3D12SerializeRootSignature");
    V.serialize_vrs = (PFN_SerializeVRS)dlsym(d, "D3D12SerializeVersionedRootSignature");
    V.deser = (PFN_Deser)dlsym(d, "D3D12CreateRootSignatureDeserializer");
    V.vdeser = (PFN_Deser)dlsym(d, "D3D12CreateVersionedRootSignatureDeserializer");
    V.get_interface = (PFN_GetInterface)dlsym(d, "D3D12GetInterface");
    V.ok = V.create_device != NULL;
    LOG("d3d12: vkd3d-proton loaded%s", V.ok ? "" : " (no D3D12CreateDevice)");
}
static int vkd3d_ready(void) { pthread_once(&g_vkd3d_once, vkd3d_init); return V.ok; }

/* d3d12.dll exports (stub_d3d12.c passes the game's arguments here). */
long d3d12br_CreateDevice(void *adapter, uint32_t level, const void *riid, void **out) {
    (void)adapter;                                         /* native vkd3d-proton picks the GPU itself */
    if (!vkd3d_ready()) return E_FAIL;
    { void rt64_game_budgets(void); rt64_game_budgets(); }   /* before the renderer sizes its pools */
    HRESULT hr = V.create_device(NULL, (D3D_FEATURE_LEVEL)level, (REFIID)riid, out);
    if (hr >= 0 && out && *out) br12_register_iid(*out, (const GUID *)riid);
    LOG("d3d12: D3D12CreateDevice(level %#x%s) -> %#x", level, out ? "" : ", check only", (unsigned)hr);
    return hr;
}
long d3d12br_SerializeRootSignature(const void *desc, uint32_t version, void **blob, void **err) {
    if (!vkd3d_ready() || !V.serialize_rs) return E_FAIL;
    HRESULT hr = V.serialize_rs(desc, (D3D_ROOT_SIGNATURE_VERSION)version, (ID3DBlob **)blob, (ID3DBlob **)err);
    if (blob && *blob) br12_register(*blob, B12_ID3D10Blob);
    if (err && *err) br12_register(*err, B12_ID3D10Blob);
    return hr;
}
long d3d12br_SerializeVersionedRootSignature(const void *desc, void **blob, void **err) {
    if (!vkd3d_ready() || !V.serialize_vrs) return E_FAIL;
    HRESULT hr = V.serialize_vrs(desc, (ID3DBlob **)blob, (ID3DBlob **)err);
    if (blob && *blob) br12_register(*blob, B12_ID3D10Blob);
    if (err && *err) br12_register(*err, B12_ID3D10Blob);
    return hr;
}
long d3d12br_CreateRootSignatureDeserializer(int versioned, const void *data, size_t size, const void *riid, void **out) {
    if (!vkd3d_ready()) return E_FAIL;
    PFN_Deser f = versioned ? V.vdeser : V.deser;
    if (!f) return E_FAIL;
    HRESULT hr = f(data, size, (REFIID)riid, out);
    if (hr >= 0 && out && *out) br12_register_iid(*out, (const GUID *)riid);
    return hr;
}
long d3d12br_GetInterface(const void *clsid, const void *riid, void **out) {
    if (!vkd3d_ready() || !V.get_interface) return E_NOINTERFACE;
    HRESULT hr = V.get_interface((REFCLSID)clsid, (REFIID)riid, out);
    if (hr >= 0 && out && *out) br12_register_iid(*out, (const GUID *)riid);
    return hr;
}

/* ------------------------------------------------------------ swapchain */
typedef struct {
    IDXGIVkSurfaceFactory iface;
    atomic_uint refs;
    SDL_Window *win;
} SurfFactory;
static HRESULT STDMETHODCALLTYPE sf_QueryInterface(IDXGIVkSurfaceFactory *s, REFIID riid, void **out) {
    if (!memcmp(riid, &IID_IUnknown, sizeof(GUID)) || !memcmp(riid, &IID_IDXGIVkSurfaceFactory, sizeof(GUID))) {
        *out = s; s->lpVtbl->AddRef(s); return S_OK;
    }
    *out = NULL; return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE sf_AddRef(IDXGIVkSurfaceFactory *s) { return atomic_fetch_add(&((SurfFactory *)s)->refs, 1) + 1; }
static ULONG STDMETHODCALLTYPE sf_Release(IDXGIVkSurfaceFactory *s) {
    unsigned r = atomic_fetch_sub(&((SurfFactory *)s)->refs, 1) - 1;
    if (!r) free(s);
    return r;
}
static VkResult STDMETHODCALLTYPE sf_CreateSurface(IDXGIVkSurfaceFactory *s, VkInstance inst, VkPhysicalDevice pd, VkSurfaceKHR *out) {
    (void)pd;
    SurfFactory *f = (SurfFactory *)s;
#ifdef __ANDROID__
    SDL_SysWMinfo wm; SDL_VERSION(&wm.version);
    if (!SDL_GetWindowWMInfo(f->win, &wm)) { LOG("d3d12: no native window (%s)", SDL_GetError()); return VK_ERROR_INITIALIZATION_FAILED; }
    PFN_vkCreateAndroidSurfaceKHR cs = (PFN_vkCreateAndroidSurfaceKHR)rt64_vk_gipa()(inst, "vkCreateAndroidSurfaceKHR");
    if (!cs) { LOG("d3d12: the driver has no vkCreateAndroidSurfaceKHR"); return VK_ERROR_EXTENSION_NOT_PRESENT; }
    VkAndroidSurfaceCreateInfoKHR ci = { VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR, NULL, 0, wm.info.android.window };
    VkResult r = cs(inst, &ci, NULL, out);
#else
    VkResult r = SDL_Vulkan_CreateSurface(f->win, inst, out) ? VK_SUCCESS : VK_ERROR_INITIALIZATION_FAILED;
    if (r) LOG("d3d12: SDL_Vulkan_CreateSurface: %s", SDL_GetError());
#endif
    LOG("d3d12: Vulkan surface -> %d", (int)r);
    return r;
}
static IDXGIVkSurfaceFactoryVtbl SF_VT = { sf_QueryInterface, sf_AddRef, sf_Release, sf_CreateSurface };

/* Windows layouts of the DXGI structs vkd3d-proton's headers only declare. */
typedef struct { UINT Numerator, Denominator; } W_RATIONAL;
typedef struct { UINT Width, Height; W_RATIONAL RefreshRate; DXGI_FORMAT Format; UINT ScanlineOrdering, Scaling; } W_MODE_DESC;
typedef struct { W_MODE_DESC BufferDesc; DXGI_SAMPLE_DESC SampleDesc; UINT BufferUsage, BufferCount; HWND OutputWindow;
                 BOOL Windowed; UINT SwapEffect, Flags; } W_SWAP_CHAIN_DESC;
typedef struct { UINT PresentCount, PresentRefreshCount, SyncRefreshCount; int64_t SyncQPCTime, SyncGPUTime; } W_FRAME_STATISTICS;
typedef struct { W_RATIONAL RefreshRate; UINT ScanlineOrdering, Scaling; BOOL Windowed; } W_FULLSCREEN_DESC;
#define DXGI_ERROR_FRAME_STATISTICS_DISJOINT_ ((HRESULT)0x887A000B)

/* vkd3d-proton's headers end at IDXGISwapChain3; IDXGISwapChain4 adds SetHDRMetaData. */
typedef struct IDXGISwapChain4 { const struct IDXGISwapChain4Vtbl *lpVtbl; } IDXGISwapChain4;
typedef struct IDXGISwapChain4Vtbl {
    IDXGISwapChain3Vtbl s3;
    HRESULT (STDMETHODCALLTYPE *SetHDRMetaData)(IDXGISwapChain4 *This, DXGI_HDR_METADATA_TYPE type, UINT size, void *data);
} IDXGISwapChain4Vtbl;
static const GUID IID_IDXGISwapChain4_ = { 0x3d585d5a, 0xbd4a, 0x489e, { 0xb1, 0xf4, 0x3d, 0xbc, 0xb6, 0x45, 0x2f, 0xfb } };
#define IID_IDXGISwapChain4 IID_IDXGISwapChain4_

typedef struct {
    IDXGISwapChain4 iface;
    atomic_uint refs;
    IDXGIVkSwapChain *vk;
    DXGI_SWAP_CHAIN_DESC1 desc;
    HWND guest_hwnd;
    void *guest_factory;
    UINT present_count;
    BOOL fullscreen;
} SwapChain;
#define SC(s) ((SwapChain *)(s))

static HRESULT STDMETHODCALLTYPE sc_QueryInterface(IDXGISwapChain4 *s, REFIID riid, void **out) {
    static const GUID *const OK[] = { &IID_IUnknown, &IID_IDXGIObject, &IID_IDXGIDeviceSubObject, &IID_IDXGISwapChain,
                                      &IID_IDXGISwapChain1, &IID_IDXGISwapChain2, &IID_IDXGISwapChain3, &IID_IDXGISwapChain4 };
    for (unsigned i = 0; i < sizeof OK / sizeof *OK; i++)
        if (!memcmp(riid, OK[i], sizeof(GUID))) { *out = s; atomic_fetch_add(&SC(s)->refs, 1); return S_OK; }
    *out = NULL; return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE sc_AddRef(IDXGISwapChain4 *s) { return atomic_fetch_add(&SC(s)->refs, 1) + 1; }
static ULONG STDMETHODCALLTYPE sc_Release(IDXGISwapChain4 *s) {
    unsigned r = atomic_fetch_sub(&SC(s)->refs, 1) - 1;
    if (!r) { IDXGIVkSwapChain_Release(SC(s)->vk); free(s); }
    return r;
}
static HRESULT STDMETHODCALLTYPE sc_SetPrivateData(IDXGISwapChain4 *s, REFGUID g, UINT n, const void *d) { (void)s; (void)g; (void)n; (void)d; return S_OK; }
static HRESULT STDMETHODCALLTYPE sc_SetPrivateDataInterface(IDXGISwapChain4 *s, REFGUID g, const IUnknown *u) { (void)s; (void)g; (void)u; return S_OK; }
static HRESULT STDMETHODCALLTYPE sc_GetPrivateData(IDXGISwapChain4 *s, REFGUID g, UINT *n, void *d) { (void)s; (void)g; (void)d; if (n) *n = 0; return DXGI_ERROR_NOT_FOUND; }
static HRESULT STDMETHODCALLTYPE sc_GetParent(IDXGISwapChain4 *s, REFIID riid, void **out) {
    (void)riid;                                            /* the game's DXGI factory (a bridge object) */
    *out = SC(s)->guest_factory; return SC(s)->guest_factory ? S_OK : E_NOINTERFACE;
}
static HRESULT STDMETHODCALLTYPE sc_GetDevice(IDXGISwapChain4 *s, REFIID riid, void **out) {
    HRESULT hr = IDXGIVkSwapChain_GetDevice(SC(s)->vk, riid, out);
    if (hr >= 0 && out && *out) br12_register_iid(*out, riid);
    return hr;
}
/* Frames shown: logged at 1, 10, 100, then every 300 with the rate since the last line,
 * so a log shows whether (and how fast) the game was drawing when it stopped. */
_Atomic unsigned long long br12_stats[4];
_Atomic unsigned br12_presents, br12_frame_us;   /* for the FPS counter (jni64.c) */
/* Viewport sizes the game draws with: each distinct one is logged once (with the frame number),
 * so a picture that fills only part of the backbuffer shows the size the game rendered at. */
void br12_viewports(unsigned n, const void *vp) {
    static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
    static unsigned seen[48][2]; static int nseen;
    const float *v = vp;
    if (!v || !n || nseen >= 48) return;
    unsigned w = (unsigned)(v[2] + 0.5f), h = (unsigned)(v[3] + 0.5f);
    pthread_mutex_lock(&lk);
    int found = 0;
    for (int i = 0; i < nseen; i++) if (seen[i][0] == w && seen[i][1] == h) { found = 1; break; }
    if (!found) { seen[nseen][0] = w; seen[nseen][1] = h; nseen++; }
    pthread_mutex_unlock(&lk);
    if (!found) LOG("d3d12: viewport %ux%u at %.0f,%.0f first used at frame %u", w, h, v[0], v[1], (unsigned)br12_presents);
}
/* pipeline states made so far (each costs vkd3d + driver memory): in the frame log, and every 250 */
static _Atomic unsigned g_pso_n, g_pso_fail;
void br12_pso_created(HRESULT r) {
    unsigned n = r >= 0 ? ++g_pso_n : g_pso_n;
    if (r < 0) g_pso_fail++;
    if (r >= 0 && n % 250 == 0) LOG("d3d12: %u pipeline states created", n);
}
static void present_log(SwapChain *sc, HRESULT hr) {
    rt64_pin_fast("present");
    static double t_last; static unsigned n_last; static unsigned long long s_last[4];
    if (hr < 0) { static int said; if (said++ < 10) LOG("d3d12: Present -> %#x", (unsigned)hr); return; }
    unsigned n = ++sc->present_count;
    br12_presents++;
    br12_gt_frame();                                  /* GPU pass timer (the option; otherwise 20 s samples every 2 minutes) */
    { struct timespec tf; clock_gettime(CLOCK_MONOTONIC, &tf);
      static unsigned long long prev_ns; unsigned long long now = tf.tv_sec * 1000000000ull + tf.tv_nsec;
      if (prev_ns) br12_frame_us = (unsigned)((now - prev_ns) / 1000); prev_ns = now;
      /* GPU trace (VKD3D_QUEUE_PROFILE): vkd3d writes it through stdio, so push it to the file every
       * 5 s; otherwise a crash loses the buffered part. */
      static int trace = -1; static unsigned long long flush_ns;
      if (trace < 0) trace = getenv("VKD3D_QUEUE_PROFILE") != NULL;
      if (trace && now - flush_ns > 5000000000ull) { flush_ns = now; fflush(NULL); } }
    if (n == 1 || n == 10 || n == 100 || n % 300 == 0) {
        struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
        double t = ts.tv_sec + ts.tv_nsec / 1e9;
        unsigned long long st[4]; for (int k = 0; k < 4; k++) st[k] = br12_stats[k];
        unsigned frames = n_last ? n - n_last : n;
        if (n_last && t > t_last) LOG("d3d12: frame %u presented (%.1f fps since frame %u; per frame: %.1f draws, %.1f dispatches, %.1f indirect, %.1f submits; %u pipeline states so far)",
                                      n, (n - n_last) / (t - t_last), n_last, (double)(st[0] - s_last[0]) / frames,
                                      (double)(st[1] - s_last[1]) / frames, (double)(st[2] - s_last[2]) / frames, (double)(st[3] - s_last[3]) / frames,
                                      (unsigned)g_pso_n);
        else LOG("d3d12: frame %u presented (so far: %llu draws, %llu dispatches, %llu indirect, %llu submits)", n, st[0], st[1], st[2], st[3]);
        for (int k = 0; k < 4; k++) s_last[k] = st[k];
        { void br12_apso_report(void); br12_apso_report(); }
        t_last = t; n_last = n;
    }
}
/* Frame cap (fixed). D3D12 frames go through vkd3d-proton, which has no limiter of its own, so frames
 * are paced here with absolute deadlines (without it: 100 fps on loading screens). */
#define FRAME_CAP 60
static void frame_pace(void) {
    static unsigned long long next;
    if (!next) LOG("d3d12: frame cap %d fps", FRAME_CAP);
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    unsigned long long now = ts.tv_sec * 1000000000ull + ts.tv_nsec, period = 1000000000ull / FRAME_CAP;
    if (!next || now > next + 4 * period) next = now;     /* first frame, or far behind: restart */
    next += period;
    if (next > now) {
        struct timespec d = { (time_t)(next / 1000000000ull), (long)(next % 1000000000ull) };
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &d, NULL) == EINTR) {}
    }
}
/* Present with vsync even when the game asks for none (VSync = 0 → sync interval 0 →
 * vkd3d picks an immediate/mailbox mode): on Android that tears (0.1.28: "the video had a bunch
 * of tearing"). The frame cap still decides the rate; FIFO only lines frames up with the screen. */
static UINT no_tear(UINT sync) { return sync ? sync : 1; }
static HRESULT STDMETHODCALLTYPE sc_Present(IDXGISwapChain4 *s, UINT sync, UINT flags) {
    frame_pace();
    sync = no_tear(sync);
    HRESULT hr = IDXGIVkSwapChain_Present(SC(s)->vk, sync, flags, NULL);
    present_log(SC(s), hr);
    return hr;
}
static HRESULT STDMETHODCALLTYPE sc_GetBuffer(IDXGISwapChain4 *s, UINT i, REFIID riid, void **out) {
    HRESULT hr = IDXGIVkSwapChain_GetImage(SC(s)->vk, i, riid, out);
    if (hr >= 0 && out && *out) br12_register_iid(*out, riid);
    return hr;
}
static HRESULT STDMETHODCALLTYPE sc_SetFullscreenState(IDXGISwapChain4 *s, BOOL fs, IDXGIOutput *o) { (void)o; SC(s)->fullscreen = fs; return S_OK; }
static HRESULT STDMETHODCALLTYPE sc_GetFullscreenState(IDXGISwapChain4 *s, BOOL *fs, IDXGIOutput **o) {
    if (fs) *fs = SC(s)->fullscreen; if (o) *o = NULL; return S_OK;
}
static HRESULT STDMETHODCALLTYPE sc_GetDesc(IDXGISwapChain4 *s, DXGI_SWAP_CHAIN_DESC *dd) {
    W_SWAP_CHAIN_DESC *d = (W_SWAP_CHAIN_DESC *)dd;
    if (!d) return E_INVALIDARG;
    const DXGI_SWAP_CHAIN_DESC1 *a = &SC(s)->desc;
    memset(d, 0, sizeof *d);
    d->BufferDesc.Width = a->Width; d->BufferDesc.Height = a->Height; d->BufferDesc.Format = a->Format;
    d->BufferDesc.RefreshRate.Numerator = 60; d->BufferDesc.RefreshRate.Denominator = 1;
    d->SampleDesc = a->SampleDesc; d->BufferUsage = a->BufferUsage; d->BufferCount = a->BufferCount;
    d->OutputWindow = SC(s)->guest_hwnd; d->Windowed = !SC(s)->fullscreen; d->SwapEffect = a->SwapEffect; d->Flags = a->Flags;
    return S_OK;
}
static HRESULT resize(SwapChain *sc, UINT count, UINT w, UINT h, DXGI_FORMAT fmt, UINT flags, const UINT *masks, IUnknown *const *queues) {
    DXGI_SWAP_CHAIN_DESC1 d = sc->desc;
    if (count) d.BufferCount = count;
    if (w) d.Width = w;
    if (h) d.Height = h;
    if (fmt) d.Format = fmt;
    d.Flags = flags;
    HRESULT hr = IDXGIVkSwapChain_ChangeProperties(sc->vk, &d, masks, queues);
    if (hr >= 0) sc->desc = d;
    LOG("d3d12: swapchain resize %ux%u, %u buffers -> %#x", d.Width, d.Height, d.BufferCount, (unsigned)hr);
    return hr;
}
static HRESULT STDMETHODCALLTYPE sc_ResizeBuffers(IDXGISwapChain4 *s, UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT fl) { return resize(SC(s), n, w, h, f, fl, NULL, NULL); }
static HRESULT STDMETHODCALLTYPE sc_ResizeTarget(IDXGISwapChain4 *s, const DXGI_MODE_DESC *m) { (void)s; (void)m; return S_OK; }
static HRESULT STDMETHODCALLTYPE sc_GetContainingOutput(IDXGISwapChain4 *s, IDXGIOutput **o) { (void)s; if (o) *o = NULL; return DXGI_ERROR_UNSUPPORTED; }
static HRESULT STDMETHODCALLTYPE sc_GetFrameStatistics(IDXGISwapChain4 *s, DXGI_FRAME_STATISTICS *st) { (void)s; if (st) memset(st, 0, sizeof(W_FRAME_STATISTICS)); return DXGI_ERROR_FRAME_STATISTICS_DISJOINT_; }
static HRESULT STDMETHODCALLTYPE sc_GetLastPresentCount(IDXGISwapChain4 *s, UINT *n) { if (n) *n = SC(s)->present_count; return S_OK; }
static HRESULT STDMETHODCALLTYPE sc_GetDesc1(IDXGISwapChain4 *s, DXGI_SWAP_CHAIN_DESC1 *d) { if (!d) return E_INVALIDARG; *d = SC(s)->desc; return S_OK; }
static HRESULT STDMETHODCALLTYPE sc_GetFullscreenDesc(IDXGISwapChain4 *s, DXGI_SWAP_CHAIN_FULLSCREEN_DESC *dd) {
    W_FULLSCREEN_DESC *d = (W_FULLSCREEN_DESC *)dd;
    if (!d) return E_INVALIDARG;
    memset(d, 0, sizeof *d); d->RefreshRate.Numerator = 60; d->RefreshRate.Denominator = 1; d->Windowed = !SC(s)->fullscreen; return S_OK;
}
static HRESULT STDMETHODCALLTYPE sc_GetHwnd(IDXGISwapChain4 *s, HWND *h) { if (!h) return E_INVALIDARG; *h = SC(s)->guest_hwnd; return S_OK; }
static HRESULT STDMETHODCALLTYPE sc_GetCoreWindow(IDXGISwapChain4 *s, REFIID r, void **o) { (void)s; (void)r; if (o) *o = NULL; return DXGI_ERROR_INVALID_CALL; }
static HRESULT STDMETHODCALLTYPE sc_Present1(IDXGISwapChain4 *s, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS *p) {
    frame_pace();
    sync = no_tear(sync);
    HRESULT hr = IDXGIVkSwapChain_Present(SC(s)->vk, sync, flags, p);
    present_log(SC(s), hr);
    return hr;
}
static BOOL STDMETHODCALLTYPE sc_IsTemporaryMonoSupported(IDXGISwapChain4 *s) { (void)s; return FALSE; }
static HRESULT STDMETHODCALLTYPE sc_GetRestrictToOutput(IDXGISwapChain4 *s, IDXGIOutput **o) { (void)s; if (o) *o = NULL; return S_OK; }
static HRESULT STDMETHODCALLTYPE sc_SetBackgroundColor(IDXGISwapChain4 *s, const DXGI_RGBA *c) { (void)s; (void)c; return S_OK; }
static HRESULT STDMETHODCALLTYPE sc_GetBackgroundColor(IDXGISwapChain4 *s, DXGI_RGBA *c) { (void)s; if (c) memset(c, 0, 4 * sizeof(float)); return S_OK; }
static HRESULT STDMETHODCALLTYPE sc_SetRotation(IDXGISwapChain4 *s, DXGI_MODE_ROTATION r) { (void)s; return r <= DXGI_MODE_ROTATION_IDENTITY ? S_OK : DXGI_ERROR_UNSUPPORTED; }
static HRESULT STDMETHODCALLTYPE sc_GetRotation(IDXGISwapChain4 *s, DXGI_MODE_ROTATION *r) { (void)s; if (r) *r = DXGI_MODE_ROTATION_IDENTITY; return S_OK; }
static HRESULT STDMETHODCALLTYPE sc_SetSourceSize(IDXGISwapChain4 *s, UINT w, UINT h) { (void)s; (void)w; (void)h; return S_OK; }
static HRESULT STDMETHODCALLTYPE sc_GetSourceSize(IDXGISwapChain4 *s, UINT *w, UINT *h) { if (w) *w = SC(s)->desc.Width; if (h) *h = SC(s)->desc.Height; return S_OK; }
static HRESULT STDMETHODCALLTYPE sc_SetMaximumFrameLatency(IDXGISwapChain4 *s, UINT n) { return IDXGIVkSwapChain_SetFrameLatency(SC(s)->vk, n); }
static HRESULT STDMETHODCALLTYPE sc_GetMaximumFrameLatency(IDXGISwapChain4 *s, UINT *n) { if (!n) return E_INVALIDARG; *n = IDXGIVkSwapChain_GetFrameLatency(SC(s)->vk); return S_OK; }
static HANDLE STDMETHODCALLTYPE sc_GetFrameLatencyWaitableObject(IDXGISwapChain4 *s) { return IDXGIVkSwapChain_GetFrameLatencyEvent(SC(s)->vk); }
static HRESULT STDMETHODCALLTYPE sc_SetMatrixTransform(IDXGISwapChain4 *s, const DXGI_MATRIX_3X2_F *m) { (void)s; (void)m; return S_OK; }
static HRESULT STDMETHODCALLTYPE sc_GetMatrixTransform(IDXGISwapChain4 *s, DXGI_MATRIX_3X2_F *m) { (void)s; (void)m; return DXGI_ERROR_INVALID_CALL; }
static UINT STDMETHODCALLTYPE sc_GetCurrentBackBufferIndex(IDXGISwapChain4 *s) { return IDXGIVkSwapChain_GetImageIndex(SC(s)->vk); }
static HRESULT STDMETHODCALLTYPE sc_CheckColorSpaceSupport(IDXGISwapChain4 *s, DXGI_COLOR_SPACE_TYPE cs, UINT *f) {
    (void)s; if (!f) return E_INVALIDARG; *f = cs == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 ? 1 /* PRESENT */ : 0; return S_OK;
}
static HRESULT STDMETHODCALLTYPE sc_SetColorSpace1(IDXGISwapChain4 *s, DXGI_COLOR_SPACE_TYPE cs) { (void)s; return cs == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 ? S_OK : E_INVALIDARG; }
static HRESULT STDMETHODCALLTYPE sc_ResizeBuffers1(IDXGISwapChain4 *s, UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT fl, const UINT *masks, IUnknown *const *queues) {
    return resize(SC(s), n, w, h, f, fl, masks, queues);
}
static HRESULT STDMETHODCALLTYPE sc_SetHDRMetaData(IDXGISwapChain4 *s, DXGI_HDR_METADATA_TYPE t, UINT n, void *d) { (void)s; (void)n; (void)d; return t == DXGI_HDR_METADATA_TYPE_NONE ? S_OK : S_OK; }

#define F3(f) (void *)f
static IDXGISwapChain4Vtbl SC_VT = { {
    F3(sc_QueryInterface), F3(sc_AddRef), F3(sc_Release),
    F3(sc_SetPrivateData), F3(sc_SetPrivateDataInterface), F3(sc_GetPrivateData), F3(sc_GetParent),
    F3(sc_GetDevice),
    F3(sc_Present), F3(sc_GetBuffer), F3(sc_SetFullscreenState), F3(sc_GetFullscreenState), F3(sc_GetDesc), F3(sc_ResizeBuffers), F3(sc_ResizeTarget),
    F3(sc_GetContainingOutput), F3(sc_GetFrameStatistics), F3(sc_GetLastPresentCount),
    F3(sc_GetDesc1), F3(sc_GetFullscreenDesc), F3(sc_GetHwnd), F3(sc_GetCoreWindow), F3(sc_Present1), F3(sc_IsTemporaryMonoSupported),
    F3(sc_GetRestrictToOutput), F3(sc_SetBackgroundColor), F3(sc_GetBackgroundColor), F3(sc_SetRotation), F3(sc_GetRotation),
    F3(sc_SetSourceSize), F3(sc_GetSourceSize), F3(sc_SetMaximumFrameLatency), F3(sc_GetMaximumFrameLatency), F3(sc_GetFrameLatencyWaitableObject),
    F3(sc_SetMatrixTransform), F3(sc_GetMatrixTransform),
    F3(sc_GetCurrentBackBufferIndex), F3(sc_CheckColorSpaceSupport), F3(sc_SetColorSpace1), F3(sc_ResizeBuffers1),
    }, sc_SetHDRMetaData,
};

static void map_put_locked(uint64_t fn, Br12Conv conv) { pthread_mutex_lock(&g_lock); map_put(fn, conv); pthread_mutex_unlock(&g_lock); }
static void c_SetHDRMetaData(CPU *c, void *fn) {
    HRESULT r = ((HRESULT (*)(IDXGISwapChain4 *, DXGI_HDR_METADATA_TYPE, UINT, void *))fn)(
        (IDXGISwapChain4 *)(uintptr_t)c->r[1], (DXGI_HDR_METADATA_TYPE)c->r[2], (UINT)c->r[8], (void *)(uintptr_t)c->r[9]);
    c->r[0] = (uint32_t)r; c->r[4] += 8;
}

/* IDXGIFactory2::CreateSwapChainForHwnd (and CreateSwapChain) with a D3D12 queue as the device. */
long d3d12br_create_swapchain(void *queue, void *sdl_window, void *guest_hwnd, const void *desc1, void *guest_factory, void **out) {
    if (!out) return DXGI_ERROR_INVALID_CALL;
    *out = NULL;
    IDXGIVkSwapChainFactory *fac = NULL;
    HRESULT hr = ID3D12CommandQueue_QueryInterface((ID3D12CommandQueue *)queue, &IID_IDXGIVkSwapChainFactory, (void **)&fac);
    if (hr < 0 || !fac) { LOG("d3d12: the queue has no swapchain factory (%#x)", (unsigned)hr); return DXGI_ERROR_INVALID_CALL; }
    SurfFactory *sf = calloc(1, sizeof *sf);
    sf->iface.lpVtbl = &SF_VT; atomic_init(&sf->refs, 1); sf->win = sdl_window;
    DXGI_SWAP_CHAIN_DESC1 d = *(const DXGI_SWAP_CHAIN_DESC1 *)desc1;
    if (d.BufferCount < 2) d.BufferCount = 2;              /* flip model needs two */
    if (d.SwapEffect != DXGI_SWAP_EFFECT_FLIP_DISCARD && d.SwapEffect != DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL) d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    /* The game asks for DXGI_SCALING_NONE (its window is the render size, 384x216 etc.). vkd3d-proton
     * honours that by drawing the backbuffer 1:1 into the top-left of the screen-sized Vulkan swapchain
     * (swapchain.c: viewport = desc.Width x desc.Height). The phone's window is always the whole panel,
     * so stretch it to fill the screen instead. */
    unsigned scaling_in = d.Scaling;
    d.Scaling = DXGI_SCALING_STRETCH;
    IDXGIVkSwapChain *vk = NULL;
    hr = IDXGIVkSwapChainFactory_CreateSwapChain(fac, &sf->iface, &d, &vk);
    IDXGIVkSwapChainFactory_Release(fac);
    sf->iface.lpVtbl->Release(&sf->iface);
    LOG("d3d12: swapchain %ux%u format %d, %u buffers, scaling %u -> stretch -> %#x", d.Width, d.Height, d.Format, d.BufferCount, scaling_in, (unsigned)hr);
    if (hr < 0 || !vk) return hr < 0 ? hr : E_FAIL;
    SwapChain *sc = calloc(1, sizeof *sc);
    sc->iface.lpVtbl = &SC_VT; atomic_init(&sc->refs, 1);
    sc->vk = vk; sc->desc = d; sc->guest_hwnd = guest_hwnd; sc->guest_factory = guest_factory;
    br12_register(sc, B12_IDXGISwapChain3);
    map_put_locked((uint64_t)(uintptr_t)sc_SetHDRMetaData, c_SetHDRMetaData);
    *out = sc;
    return S_OK;
}

/* ---- Shadows off: skip the shadow-map passes ----
 * With shadows off the game already submits no casters (lift64 PRE_PATCH), but
 * it still clears and fills its shadow maps every frame (atlases 3072², 1792², 1536², 1408²). A depth
 * view whose texture is square and at least 1024 wide is taken as a shadow map (the scene depth is
 * 384x216). While one is bound with no colour targets, draws are dropped; each shadow map is cleared
 * once (so it holds "nothing casts a shadow") and later clears are dropped. */
extern int rt64_no_shadows;
/* ---- Shadowmap Quality: the shadow atlas made smaller ----
 * The game keeps every shadow map (sun cascades, lamps) in one 8192x5120 D16 depth atlas (ShadowMapManager,
 * f_141741B70; 80 MB in its own RT/DS heap) and computes shadow UVs with hard-coded 1/8192 and 1/5120.
 * The UVs are normalized, so the atlas texture can be smaller as long as everything drawn into it is
 * scaled the same way: the atlas is created at 1/8 ("256") or 1/16 (Off) size, and viewports, scissor
 * rects and clear rects used while it is bound are scaled. Resources the game places in that heap are
 * made committed instead, so the 81 MB heap itself shrinks to 64 KB. */
static int scl_slot(uintptr_t cl);
#define ATLAS_W 8192u
#define ATLAS_H 5120u
static _Atomic uintptr_t g_atlas_res[4];
static _Atomic uintptr_t g_shadow_heap[4];
static D3D12_HEAP_PROPERTIES g_shadow_heap_props;
static float atlas_scale(void) { extern int rt64_shadow_q; return rt64_shadow_q == 0 ? 1.0f / 16 : rt64_shadow_q == 1 ? 1.0f / 8 : 1.0f; }
int br12_is_atlas(void *res) {
    for (int i = 0; i < 4; i++) if (res && atomic_load(&g_atlas_res[i]) == (uintptr_t)res) return 1;
    return 0;
}
/* ---- 0.1.126 (TJ): the game's fixed 1920x1080 render target ----
 * Whatever the render resolution, the game makes one 1920x1080 colour target (seen in the GPU profile as a
 * 1920x1080 one-target draw, 4-7.5 ms). rt64_fixrt_q: Full (as the game makes it), Half,
 * Quarter or Eighth. Like the shadow atlas: the texture is made smaller (its own committed memory) and
 * viewports, scissors and clear rects are scaled while it is the first bound render target; shaders that
 * sample it use 0..1 coordinates, so they follow. */
/* 0.1.133 (TJ: reduce it, "I don't think it's the UI"): always 1/16 = 120x67 (level 4). */
int rt64_fixrt_q = 5;                                       /* 0 Full, 1 1/2, 2 1/4, 3 1/8, 4 1/16, 5 1280x720 (main_android.c) */
/* 0.1.134 (TJ): the fixed 1920x1080 target is the UI; kept at 720p (2/3 per side), not 1/16 */
static float fixrt_scale(void) { return rt64_fixrt_q <= 0 ? 1.0f : rt64_fixrt_q == 5 ? 2.0f / 3.0f : 1.0f / (float)(1 << (rt64_fixrt_q > 4 ? 4 : rt64_fixrt_q)); }
static _Atomic uintptr_t g_fixrt_res[16];
static int fixrt_is(void *res) {
    for (int i = 0; i < 16; i++) if (res && atomic_load(&g_fixrt_res[i]) == (uintptr_t)res) return 1;
    return 0;
}
static int fixrt_match(const D3D12_RESOURCE_DESC *d) {
    return rt64_fixrt_q > 0 && d && d->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d->Width == 1920 && d->Height == 1080 &&
           d->DepthOrArraySize == 1 && d->MipLevels <= 1 && (d->Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) && !(d->Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
}
static HRESULT fixrt_make(void *dev, const D3D12_HEAP_PROPERTIES *hp, const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES st,
                          const D3D12_CLEAR_VALUE *cv, REFIID riid, void **out) {
    D3D12_RESOURCE_DESC d = *desc; float k = fixrt_scale();
    d.Width = (UINT64)(1920 * k + 0.999f); d.Height = (UINT)(1080 * k + 0.999f); d.Alignment = 0;   /* 0.1.133: rounded up (1/16 = 120x68), so scaled viewports and scissors stay inside */
    ID3D12Device *dv = dev;
    HRESULT hr = dv->lpVtbl->CreateCommittedResource(dv, hp, D3D12_HEAP_FLAG_NONE, &d, st, cv, riid, out);
    if (hr >= 0 && out && *out) {
        br12_register_iid(*out, riid);
        int i = 0; for (; i < 16; i++) { uintptr_t z = 0; if (atomic_compare_exchange_strong(&g_fixrt_res[i], &z, (uintptr_t)*out)) break; }
        LOG("d3d12: fixed 1920x1080 target (format %u) made %llux%u%s", (unsigned)d.Format, (unsigned long long)d.Width, d.Height, i == 16 ? " (list full: not scaled)" : "");
    } else LOG("d3d12: fixed 1920x1080 target at %llux%u failed %#x", (unsigned long long)d.Width, d.Height, (unsigned)hr);
    return hr;
}
static __thread int t_heap_kind;          /* set by br12_heap_desc_fix for br12_heap_created: 1 shadow, 2 texture proxy */
static __thread D3D12_HEAP_DESC t_heap_orig;
static int tex_max_side(void);
/* 0.1.104: off by default (TJ: "keep the geometry block as it was"; the game places one 768 MB buffer in it anyway) */
static int geo_lazy_on(void) { static int v = -1; if (v < 0) { const char *e = getenv("RT64_GEO_LAZY"); v = e && *e == '1'; } return v; }
const D3D12_HEAP_DESC *br12_heap_desc_fix(const D3D12_HEAP_DESC *d, D3D12_HEAP_DESC *tmp) {
    extern int rt64_shadow_q;
    t_heap_kind = 0;
    if (!d) return d;
    /* the shadow heap: RT/DS only (deny buffers 0x4, deny non-RT/DS textures 0x80), 80-82 MB (83 MB on the stock Adreno 810 driver: 0.1.107 takes up to 88) */
    if (rt64_shadow_q != 2 && (d->Flags & 0x84) == 0x84 && d->SizeInBytes >= (80ull << 20) && d->SizeInBytes <= (88ull << 20)) {
        *tmp = *d; tmp->SizeInBytes = 64 << 10; g_shadow_heap_props = d->Properties;
        t_heap_kind = 1;
        return tmp;
    }
    /* texture proxies (0.1.51): a DEFAULT heap that may hold ordinary textures (flags only from
       deny-buffers 0x4 / deny-RT-DS 0x40) is made 4 KB. Textures placed into it become committed
       resources with their largest mips left out (texture downscaling); anything else placed into
       it goes into the real heap, made at the first such placement. */
    int gpu_only = d->Properties.Type == D3D12_HEAP_TYPE_DEFAULT ||
                   (d->Properties.Type == D3D12_HEAP_TYPE_CUSTOM && d->Properties.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE);
    /* 0.1.103: the geometry heap (ManagedBuffer: one buffers-only heap, flags 0xc0, CPU-visible, 768 MB at
       geo 768) is a proxy too: each buffer placed in it becomes its own committed buffer with the same heap
       properties, so GPU memory follows what the game has really placed, not the whole 768 MB from the start.
       RT64_GEO_LAZY=0 makes it one real heap again. */
    if ((d->Flags & 0xc4u) == 0xc0u && d->SizeInBytes >= (128ull << 20) && geo_lazy_on()) {
        *tmp = *d; tmp->SizeInBytes = 64u << 10; t_heap_orig = *d;
        t_heap_kind = 3;
        return tmp;
    }
    if (tex_max_side() && gpu_only && (d->Flags & ~0x44u) == 0 && d->SizeInBytes > (64u << 10)) {
        *tmp = *d; tmp->SizeInBytes = 4096; t_heap_orig = *d;
        t_heap_kind = 2;
        return tmp;
    }
    return d;
}
void br12_shadow_heap_mark(void *heap) {
    for (int i = 0; i < 4; i++) { uintptr_t z = 0; if (atomic_compare_exchange_strong(&g_shadow_heap[i], &z, (uintptr_t)heap)) break; }
    LOG("d3d12: shadow heap (80-88 MB) -> 64 KB (its resources are made separately)");
}

/* ---- texture downscaling: proxy heaps and shrunk textures ---- */
static int tex_max_side(void) {
    static int v = -1;
    /* 128 since 0.1.54 (256 before); 64 since 0.1.63: the in-game freezes start when GPU memory reaches
       the 2 GB driver limit (logs 907de418, 5d880ac7, 0bcc50d5), so textures are kept smaller still */
    /* 0.1.64: the settings have RT64_TEX_MAX=4: the smallest a
       block-compressed texture can be (one 4x4 block); shrink_k / tex_create keep BC sizes multiples of 4 */
    if (v < 0) { const char *e = getenv("RT64_TEX_MAX"); v = e ? atoi(e) : 64; if (v && v < 4) v = 4; }
    return v;
}
typedef struct { D3D12_HEAP_DESC desc; ID3D12Heap *real; } Proxy;
#define PX_N 16384
static uintptr_t g_px_key[PX_N]; static Proxy g_px[PX_N];
static pthread_mutex_t g_px_mu = PTHREAD_MUTEX_INITIALIZER;
static unsigned px_hash(uintptr_t k) { return (unsigned)((k >> 4) * 0x9E3779B1u) & (PX_N - 1); }
static Proxy *px_find(uintptr_t k) {                     /* under g_px_mu */
    for (unsigned i = px_hash(k), n = 0; n < PX_N; i = (i + 1) & (PX_N - 1), n++) {
        if (g_px_key[i] == k) return &g_px[i];
        if (!g_px_key[i]) return NULL;
    }
    return NULL;
}
static void px_put(uintptr_t k, const D3D12_HEAP_DESC *d) {
    pthread_mutex_lock(&g_px_mu);
    Proxy *p = px_find(k);
    if (!p) for (unsigned i = px_hash(k), n = 0; n < PX_N; i = (i + 1) & (PX_N - 1), n++)
        if (g_px_key[i] <= 1) { g_px_key[i] = k; p = &g_px[i]; break; }
    if (p) { p->desc = *d; p->real = NULL; }
    pthread_mutex_unlock(&g_px_mu);
}
static uint64_t pack_max_bytes(void);
static unsigned g_px_made, g_px_real;
/* 0.1.103: geometry heap proxies and the buffers made for them (live bytes, for the log) */
static _Atomic uintptr_t g_geo_heap[4];
static void geo_heap_add(uintptr_t h) { for (int i = 0; i < 4; i++) { uintptr_t z = 0; if (atomic_compare_exchange_strong(&g_geo_heap[i], &z, h)) return; } }
static int geo_heap_is(uintptr_t h) { for (int i = 0; i < 4; i++) if (h && atomic_load(&g_geo_heap[i]) == h) return 1; return 0; }
#define GEOB_N 16384
static uintptr_t g_geob_key[GEOB_N]; static uint64_t g_geob_sz[GEOB_N];
static pthread_mutex_t g_geob_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_geo_live, g_geo_peak; static unsigned g_geo_n;
static void geob_add(uintptr_t res, uint64_t sz) {
    pthread_mutex_lock(&g_geob_mu);
    for (unsigned i = px_hash(res) & (GEOB_N - 1), n = 0; n < GEOB_N; i = (i + 1) & (GEOB_N - 1), n++)
        if (g_geob_key[i] <= 1) { g_geob_key[i] = res; g_geob_sz[i] = sz; g_geo_live += sz; g_geo_n++; if (g_geo_live > g_geo_peak) g_geo_peak = g_geo_live; break; }
    pthread_mutex_unlock(&g_geob_mu);
}
static void geob_del(uintptr_t res) {
    if (!g_geo_n) return;
    pthread_mutex_lock(&g_geob_mu);
    for (unsigned i = px_hash(res) & (GEOB_N - 1), n = 0; n < GEOB_N; i = (i + 1) & (GEOB_N - 1), n++) {
        if (g_geob_key[i] == res) { g_geob_key[i] = 1; g_geo_live -= g_geob_sz[i]; g_geo_n--; break; }
        if (!g_geob_key[i]) break;
    }
    pthread_mutex_unlock(&g_geob_mu);
}
void br12_geo_report(void) {
    static uint64_t last; if (!g_geo_peak) return;
    pthread_mutex_lock(&g_geob_mu); uint64_t live = g_geo_live, peak = g_geo_peak; unsigned n = g_geo_n; pthread_mutex_unlock(&g_geob_mu);
    if (live == last) return; last = live;
    LOG("d3d12: geometry heap in use: %u buffers, %llu MB (peak %llu MB)", n, (unsigned long long)(live >> 20), (unsigned long long)(peak >> 20));
}
/* 0.1.132: real heaps of 8 MB and more, and how far into each the game really places (for the memory report):
 * a heap whose highest placement stays far below its size is room to give back. */
typedef struct { uintptr_t h; uint64_t size, top; unsigned n; uint32_t type, flags; } HeapUse;
#define HU_N 4096
static HeapUse g_hu[HU_N]; static int g_nhu; static pthread_mutex_t g_hu_mu = PTHREAD_MUTEX_INITIALIZER;
static void hu_add(uintptr_t h, const D3D12_HEAP_DESC *d) {
    if (!h || !d || d->SizeInBytes < (1u << 20)) return;
    pthread_mutex_lock(&g_hu_mu);
    int k = 0; while (k < g_nhu && g_hu[k].h) k++;     /* first free entry */
    if (k == g_nhu && g_nhu < HU_N) g_nhu++;
    if (k < HU_N) { g_hu[k].h = h; g_hu[k].size = d->SizeInBytes; g_hu[k].top = 0; g_hu[k].n = 0; g_hu[k].type = d->Properties.Type; g_hu[k].flags = d->Flags; }
    pthread_mutex_unlock(&g_hu_mu);
}
static void hu_place(void *dev, uintptr_t h, uint64_t off, const D3D12_RESOURCE_DESC *d) {
    if (!g_nhu || !h || !d || !dev) return;
    int k = -1;
    for (int i = 0; i < g_nhu; i++) if (g_hu[i].h == h) { k = i; break; }
    if (k < 0) return;
    D3D12_RESOURCE_ALLOCATION_INFO info = {0};
    ((ID3D12Device *)dev)->lpVtbl->GetResourceAllocationInfo((ID3D12Device *)dev, &info, 0, 1, d);
    if (info.SizeInBytes == UINT64_MAX) return;
    pthread_mutex_lock(&g_hu_mu);
    if (g_hu[k].h == h) { if (off + info.SizeInBytes > g_hu[k].top) g_hu[k].top = off + info.SizeInBytes; g_hu[k].n++; }
    pthread_mutex_unlock(&g_hu_mu);
}
static void hu_forget(uintptr_t h) {
    if (!g_nhu || !h) return;
    pthread_mutex_lock(&g_hu_mu);
    for (int i = 0; i < g_nhu; i++) if (g_hu[i].h == h) { g_hu[i].h = 0; break; }
    pthread_mutex_unlock(&g_hu_mu);
}
/* live real heaps of 1 MB+, grouped by heap type / flags / size: count, MB in all, MB up to the highest placements */
static void hu_report(void) {
    struct { uint32_t type, flags; uint64_t psz, size, top; unsigned n, nplace; } G[32]; int ng = 0;
    pthread_mutex_lock(&g_hu_mu);
    for (int i = 0; i < g_nhu; i++) if (g_hu[i].h) {
        int k;
        for (k = 0; k < ng; k++) if (G[k].type == g_hu[i].type && G[k].flags == g_hu[i].flags && G[k].psz == g_hu[i].size) break;
        if (k == ng) { if (ng == 32) continue; G[ng].type = g_hu[i].type; G[ng].flags = g_hu[i].flags; G[ng].psz = g_hu[i].size; G[ng].size = 0; G[ng].top = 0; G[ng].n = 0; G[ng].nplace = 0; ng++; }
        G[k].size += g_hu[i].size; G[k].top += g_hu[i].top; G[k].n++; G[k].nplace += g_hu[i].n;
    }
    pthread_mutex_unlock(&g_hu_mu);
    if (!ng) return;
    char line[1400]; int o = snprintf(line, sizeof line, "d3d12: live heaps 1 MB+ (type/flags: count x MB = MB, placed up to MB, placements):");
    for (int k = 0; k < ng && o < (int)sizeof line - 64; k++)
        o += snprintf(line + o, sizeof line - o, " %u/%#x: %u x %.1f = %llu, %.1f, %u;", G[k].type, G[k].flags, G[k].n, G[k].psz / 1048576.0,
                      (unsigned long long)(G[k].size >> 20), G[k].top / 1048576.0, G[k].nplace);
    LOG("%s", line);
}
void br12_heap_plain(void *heap, const D3D12_HEAP_DESC *d) { hu_add((uintptr_t)heap, d); }   /* a heap made as the game asked */
void br12_heap_created(void *heap, const D3D12_HEAP_DESC *orig) {
    if (t_heap_kind == 1) br12_shadow_heap_mark(heap);
    else if (t_heap_kind == 3) {
        px_put((uintptr_t)heap, &t_heap_orig); g_px_made++;
        geo_heap_add((uintptr_t)heap);
        LOG("d3d12: geometry heap %llu MB made on demand: its buffers are made one by one (RT64_GEO_LAZY=0 undoes it)",
            (unsigned long long)(t_heap_orig.SizeInBytes >> 20));
    }
    else if (t_heap_kind == 2) {
        px_put((uintptr_t)heap, &t_heap_orig); g_px_made++;
        if (g_px_made == 1) LOG("d3d12: texture downscaling on: textures larger than %d pixels drop their biggest mips (game heaps made on demand)", tex_max_side());
    }
    (void)orig;
}
/* shrunk textures: lock-free lookups (keys are published after the value) */
typedef struct { D3D12_RESOURCE_DESC orig; uint16_t k, m_old, m_new; uint8_t sc; } Shr;   /* sc: one-mip texture stored at 1/2^sc size */
#define SH_N 32768
static _Atomic uintptr_t g_sh_key[SH_N]; static Shr g_sh[SH_N];
static _Atomic unsigned g_sh_live;
static pthread_mutex_t g_sh_mu = PTHREAD_MUTEX_INITIALIZER;
static const Shr *sh_find(const void *res) {
    if (!res || !atomic_load_explicit(&g_sh_live, memory_order_relaxed)) return NULL;
    uintptr_t k = (uintptr_t)res;
    for (unsigned i = px_hash(k) & (SH_N - 1), n = 0; n < 64; i = (i + 1) & (SH_N - 1), n++) {
        uintptr_t v = atomic_load_explicit(&g_sh_key[i], memory_order_acquire);
        if (v == k) return &g_sh[i];
        if (!v) return NULL;
    }
    return NULL;
}
static int sh_put(const void *res, const Shr *e) {
    uintptr_t k = (uintptr_t)res; int ok = 0;
    pthread_mutex_lock(&g_sh_mu);
    for (unsigned i = px_hash(k) & (SH_N - 1), n = 0; n < 64; i = (i + 1) & (SH_N - 1), n++) {
        uintptr_t v = atomic_load(&g_sh_key[i]);
        if (v == k) { g_sh[i] = *e; ok = 1; break; }
    }
    if (!ok) for (unsigned i = px_hash(k) & (SH_N - 1), n = 0; n < 64; i = (i + 1) & (SH_N - 1), n++) {
        uintptr_t v = atomic_load(&g_sh_key[i]);
        if (v <= 1) { g_sh[i] = *e; atomic_store_explicit(&g_sh_key[i], k, memory_order_release); g_sh_live++; ok = 1; break; }
    }
    pthread_mutex_unlock(&g_sh_mu);
    return ok;
}
static void sh_del(const void *res) {
    uintptr_t k = (uintptr_t)res;
    pthread_mutex_lock(&g_sh_mu);
    for (unsigned i = px_hash(k) & (SH_N - 1), n = 0; n < 64; i = (i + 1) & (SH_N - 1), n++) {
        uintptr_t v = atomic_load(&g_sh_key[i]);
        if (v == k) { atomic_store(&g_sh_key[i], 1); g_sh_live--; break; }
        if (!v) break;
    }
    pthread_mutex_unlock(&g_sh_mu);
}
/* final Release of any D3D12 object: forget proxies and shrunk textures */
static void mapped_forget(const void *res);
static _Atomic unsigned g_pack_n, g_pack_live, g_alias_n; static _Atomic uint64_t g_pack_bytes;   /* small-texture packing (below) */
static void slab_forget(const void *res);
void br12_released(void *obj) {
    hu_forget((uintptr_t)obj);
    if (sh_find(obj)) sh_del(obj);
    geob_del((uintptr_t)obj);
    slab_forget(obj);
    if (g_nbig2) { pthread_mutex_lock(&g_big2_mu); for (int i = 0; i < g_nbig2; i++) if (g_big2[i].obj == (uintptr_t)obj) { g_big2[i] = g_big2[--g_nbig2]; break; } pthread_mutex_unlock(&g_big2_mu); }
    mapped_forget(obj);
    if (!g_px_made) return;
    pthread_mutex_lock(&g_px_mu);
    Proxy *p = px_find((uintptr_t)obj);
    if (p) {
        ID3D12Heap *real = p->real;
        g_px_key[p - g_px] = 1; p->real = NULL;
        pthread_mutex_unlock(&g_px_mu);
        if (real) real->lpVtbl->Release(real);
        return;
    }
    pthread_mutex_unlock(&g_px_mu);
}
void br12_heap_getdesc(void *heap, D3D12_HEAP_DESC *d) {
    if (!d || !g_px_made) return;
    pthread_mutex_lock(&g_px_mu);
    Proxy *p = px_find((uintptr_t)heap);
    if (p) *d = p->desc;
    pthread_mutex_unlock(&g_px_mu);
}
void br12_res_getdesc(void *res, D3D12_RESOURCE_DESC *d) {
    const Shr *e = sh_find(res);
    if (e && d) *d = e->orig;
}
/* 0.1.78: the same for ID3D12Resource2::GetDesc1. Without it the game saw the downscaled size of every
   texture it made with CreateCommittedResource2 (0.1.75: killed for low memory seconds after the menu). */
void br12_res_getdesc1(void *res, D3D12_RESOURCE_DESC1 *d) {
    const Shr *e = sh_find(res);
    if (!e || !d) return;
    const D3D12_RESOURCE_DESC *o = &e->orig;
    d->Dimension = o->Dimension; d->Alignment = o->Alignment; d->Width = o->Width; d->Height = o->Height;
    d->DepthOrArraySize = o->DepthOrArraySize; d->MipLevels = o->MipLevels; d->Format = o->Format;
    d->SampleDesc = o->SampleDesc; d->Layout = o->Layout; d->Flags = o->Flags;
}
static int fmt_is_bc(DXGI_FORMAT f) { return (f >= 70 && f <= 84) || (f >= 94 && f <= 99); }
static unsigned bc_block_bytes(DXGI_FORMAT f) { return (f >= 70 && f <= 72) || (f >= 79 && f <= 81) ? 8 : fmt_is_bc(f) ? 16 : 0; }
static ID3D12Device *g_dev;
static _Atomic uint64_t g_sc_before, g_sc_after; static _Atomic unsigned g_sc_n, g_sc_up, g_sc_miss;
static int fmt_is_planar(DXGI_FORMAT f) { return f == 103 || f == 104 || f == 105 || f == 106 || (f >= 110 && f <= 112) || f == 130 || f == 131; }
static unsigned full_mips(uint64_t w, unsigned h) { unsigned m = 1; while (w > 1 || h > 1) { w >>= 1; h >>= 1; m++; } return m; }
static _Atomic uint64_t g_sh_before, g_sh_after, g_big1_mb; static _Atomic unsigned g_sh_n, g_big1_n;
/* how many top mips to leave out of a texture placed into a proxy heap (0 = keep it as it is) */
static unsigned shrink_k(const D3D12_RESOURCE_DESC *d, unsigned *m_out) {
    unsigned lim = (unsigned)tex_max_side();
    if (d->Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d->SampleDesc.Count > 1 || fmt_is_planar(d->Format)) return 0;
    if (d->Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS)) return 0;
    unsigned m = d->MipLevels ? d->MipLevels : full_mips(d->Width, d->Height);
    *m_out = m;
    unsigned k = 0;
    while (k + 1 < m && ((d->Width >> k) > lim || (d->Height >> k) > lim)) k++;
    if (fmt_is_bc(d->Format)) while (k && (((d->Width >> k) & 3) || ((d->Height >> k) & 3))) k--;
    return k;
}
/* 0.1.132 (TJ: "size the heaps appropriately according to the reduced textures"): the room the game sets aside to
 * upload a texture. It asks GetCopyableFootprints for every mip of the full-size texture, fills an upload buffer that
 * big row by row (f_1418F20xx/25xx/2Axx: NumRows rows of RowSizeInBytes each, at the footprint offsets), then
 * copies each mip into the texture (1418DD163 and others ask again, with the same arguments, for the copy
 * offsets). The mips that tex_create leaves out are copied for nothing: TJ's 0.1.131 log had 4 x 32 MB and a 56 MB
 * upload buffer live for texture loads. For a whole mip-dropped texture (first subresource 0, all of them) the
 * answer now gives the left-out mips no room and no rows (0 rows of 0 bytes, so nothing is written; a 4x4 or 1x1
 * footprint in 256 bytes of their own, so a copy of one stays inside the buffer), and the kept mips their real
 * footprints, packed after one another. The answer depends only on the arguments, so the fill and the copies
 * agree. Single-subresource questions and questions without layouts get the real answer. Only textures above
 * 64 KB (those can only be in a proxy heap or committed, so they really are made smaller). RT64_TEX_UPLOAD_FULL=1 off. */
static _Atomic uint64_t g_fp_full, g_fp_told; static _Atomic unsigned g_fp_n;
static int fp_on(void) { static int v = -1; if (v < 0) { const char *e = getenv("RT64_TEX_UPLOAD_FULL"); v = !(e && *e == '1'); } return v; }
/* 0.1.134 (TJ: less RAM, the phone was reading 50-115 MB/s back from the page file): the upload room for one-mip BC
 * textures, which tex_create stores at 1/2^sc size (1237 of them in TJ's 0.1.132 log, 338 MB -> 8 MB). The game still
 * set aside room for the full size and filled it all (its 32 MB staging chunks and the 56 MB upload heap), and the
 * copy then thinned it on the CPU. Now the game's own whole-texture upload (the fill helpers f_1418F20xx/25xx/2Axx,
 * and the copy f_1418DD0xx that asks again with the same arguments) is answered with the footprints of the stored,
 * smaller texture; its row loop (memcpy at 1418F22A7 / 1418F2797 / 1418F2C77, PRE_PATCH in lift64.py) writes every
 * 2^sc-th 4x4 block of every 2^sc-th block row (rt64_tex_thin_row); the copy goes straight into the texture.
 * Only those four call sites get the small answer, so any other upload path keeps full-size room and the CPU thinning.
 * A thin answer marks the layout array (per thread) so the row hook knows which rows are thin. */
static int tex_shrunk_desc(const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_DESC *o);
static int fmt_is_bc(DXGI_FORMAT f);
static unsigned bc_block_bytes(DXGI_FORMAT f);
static _Thread_local struct { const D3D12_PLACED_SUBRESOURCE_FOOTPRINT *lay; unsigned num, sc, bs; } t_thin;
static _Atomic uint64_t g_th_full, g_th_told, g_th_rows; static _Atomic unsigned g_th_n, g_th_direct, g_th_crop, g_th_oob;
static int thin_on(void) { static int v = -1; if (v < 0) { const char *e = getenv("RT64_TEX_THIN_UPLOAD"); v = !(e && *e == '0'); } return v; }
/* 0.1.135: also the copy f_1418FDxxx (ret 0x1418FDD49), which 0.1.134 left out: it asked for the full-size layout and
 * copied the thin upload as if it were full size, so the CPU thinning picked blocks out of it (TJ: textures as
 * "multicoloured blobs", 835 uploads, 0 copied straight in). Whatever copy site it is, a copy now also finds the
 * thin upload by its address (thr_note / thr_take below) and copies it as stored. */
static int thin_site(uint64_t ret) { return ret == 0x1418F212Eull || ret == 0x1418F2617ull || ret == 0x1418F2AF3ull || ret == 0x1418DD16Aull || ret == 0x1418FDD49ull; }
static int thin_copy_site(uint64_t ret) { return ret == 0x1418DD16Aull || ret == 0x1418FDD49ull; }
/* thin uploads by the CPU address of their first row: the footprint they were written with */
#define THR_N 2048
static struct { uintptr_t cpu, base; unsigned slice; D3D12_SUBRESOURCE_FOOTPRINT f; uint64_t t; } g_thr[THR_N]; static unsigned g_thr_next;
static pthread_mutex_t g_thr_mu = PTHREAD_MUTEX_INITIALIZER;
static _Atomic unsigned g_th_found, g_th_fixed, g_th_odd;
static uint64_t thr_now(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (uint64_t)ts.tv_sec; }
/* cpu = first row of this slice, base = first row of slice 0 of the same upload */
static void thr_note(uintptr_t cpu, uintptr_t base, unsigned slice, const D3D12_SUBRESOURCE_FOOTPRINT *f) {
    pthread_mutex_lock(&g_thr_mu);
    unsigned k = 0;
    for (; k < THR_N; k++) if (g_thr[k].cpu == cpu) break;
    if (k == THR_N) { k = g_thr_next; g_thr_next = (g_thr_next + 1) % THR_N; }
    g_thr[k].cpu = cpu; g_thr[k].base = base; g_thr[k].slice = slice; g_thr[k].f = *f; g_thr[k].t = thr_now();
    pthread_mutex_unlock(&g_thr_mu);
}
/* by the slice's own address, or (base, slice) when the copy was told the full-size layout; *at = the thin data */
static int thr_take(uintptr_t cpu, uintptr_t base, unsigned slice, D3D12_SUBRESOURCE_FOOTPRINT *f, uintptr_t *at) {
    int got = 0; uint64_t now = thr_now();
    pthread_mutex_lock(&g_thr_mu);
    for (unsigned k = 0; k < THR_N; k++)
        if ((cpu && g_thr[k].cpu == cpu) || (base && g_thr[k].cpu && g_thr[k].base == base && g_thr[k].slice == slice)) {
            if (now - g_thr[k].t <= 30) { *f = g_thr[k].f; *at = g_thr[k].cpu; got = 1; }
            g_thr[k].cpu = 0;
            break;
        }
    pthread_mutex_unlock(&g_thr_mu);
    return got;
}
/* is a thin upload written anywhere in [lo, hi)? (a full-size copy over it would thin it twice) */
static int thr_inside(uintptr_t lo, uintptr_t hi) {
    int got = 0; uint64_t now = thr_now();
    pthread_mutex_lock(&g_thr_mu);
    for (unsigned k = 0; k < THR_N && !got; k++) if (g_thr[k].cpu >= lo && g_thr[k].cpu < hi && now - g_thr[k].t <= 30) got = 1;
    pthread_mutex_unlock(&g_thr_mu);
    return got;
}
static int thin_answer(ID3D12Device *dv, const D3D12_RESOURCE_DESC *d, UINT first, UINT num, UINT64 base, D3D12_PLACED_SUBRESOURCE_FOOTPRINT *lay,
                       UINT *rows, UINT64 *rsz, UINT64 *total, uint64_t ret) {
    D3D12_RESOURCE_DESC o; unsigned m = 0;
    if (d->MipLevels != 1 || shrink_k(d, &m) || m != 1 || !tex_shrunk_desc(d, &o) || o.Width >= d->Width || o.MipLevels != 1) return 0;
    unsigned slices = d->DepthOrArraySize ? d->DepthOrArraySize : 1, sc = 0, bs = bc_block_bytes(d->Format);
    if (!bs || !num || first >= slices || num > slices - first) return 0;
    while ((d->Width >> sc) > o.Width) sc++;
    UINT64 T = UINT64_MAX, F = UINT64_MAX;
    dv->lpVtbl->GetCopyableFootprints(dv, &o, first, num, base, lay, rows, rsz, &T);
    if (T == UINT64_MAX) return 0;
    if (total) *total = T;
    if (lay) { t_thin.lay = lay; t_thin.num = num; t_thin.sc = sc; t_thin.bs = bs; }
    if (!thin_copy_site(ret)) {                              /* the fill helpers: what they would have set aside */
        dv->lpVtbl->GetCopyableFootprints(dv, d, first, num, base, NULL, NULL, NULL, &F);
        if (F != UINT64_MAX) { g_th_full += F; g_th_told += T; g_th_n++; }
    }
    return 1;
}
/* the game's row copy in its fill loop (dst, src = sbase + y * spitch, n bytes; layp = the layout entry it reads):
 * returns the byte count the game's memcpy should still copy (0 = done here) */
uint64_t rt64_tex_thin_row(uint64_t dst, uint64_t src, uint64_t n, uint32_t y, uint64_t sbase, uint32_t spitch, uint64_t layp) {
    (void)src;
    if (!t_thin.lay) return n;
    uintptr_t l0 = (uintptr_t)t_thin.lay;
    if (layp < l0 || layp >= l0 + sizeof(D3D12_PLACED_SUBRESOURCE_FOOTPRINT) * (uint64_t)t_thin.num || (layp - l0) % sizeof(D3D12_PLACED_SUBRESOURCE_FOOTPRINT)) return n;
    const D3D12_PLACED_SUBRESOURCE_FOOTPRINT *p = (const D3D12_PLACED_SUBRESOURCE_FOOTPRINT *)(uintptr_t)layp;
    unsigned bs = t_thin.bs, sc = t_thin.sc, dbx = p->Footprint.Width / 4, dby = p->Footprint.Height / 4;
    if (!dbx || n != (uint64_t)dbx * bs || y >= dby) { g_th_crop++; return n; }
    const uint8_t *s = (const uint8_t *)(uintptr_t)(sbase + ((uint64_t)y << sc) * spitch);
    uint8_t *o = (uint8_t *)(uintptr_t)dst;
    if (y == 0)                                                /* 0.1.135: the copy finds it by this address */
        thr_note((uintptr_t)dst, (uintptr_t)dst - (uintptr_t)(p->Offset - t_thin.lay[0].Offset), (unsigned)((layp - l0) / sizeof *p), &p->Footprint);
    if (bs == 8) for (unsigned bx = 0; bx < dbx; bx++) memcpy(o + (size_t)bx * 8, s + ((size_t)bx << sc) * 8, 8);
    else         for (unsigned bx = 0; bx < dbx; bx++) memcpy(o + (size_t)bx * 16, s + ((size_t)bx << sc) * 16, 16);
    g_th_rows++;
    return 0;
}
int br12_footprints_fix(void *dev, const void *desc, UINT first, UINT num, UINT64 base, D3D12_PLACED_SUBRESOURCE_FOOTPRINT *lay,
                        UINT *rows, UINT64 *rsz, UINT64 *total, uint64_t ret) {
    const D3D12_RESOURCE_DESC *d = desc;
    t_thin.lay = NULL;                                        /* the layout arrays live on the game's stack: never reuse a mark */
    if (dev && d && tex_max_side() && fp_on() && thin_on() && thin_site(ret) && d->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
        thin_answer(dev, d, first, num, base, lay, rows, rsz, total, ret)) return 1;
    if (!dev || !d || !lay || first || !num || !tex_max_side() || !fp_on()) return 0;
    unsigned m = 0, k = shrink_k(d, &m);
    if (!k || !m) return 0;
    unsigned slices = d->DepthOrArraySize ? d->DepthOrArraySize : 1, n = m * slices;
    if (num != n || n > 4096) return 0;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT *L = malloc(sizeof *L * n);
    UINT *R = malloc(sizeof *R * n); UINT64 *S = malloc(sizeof *S * n), T = 0;
    int done = 0;
    if (L && R && S) {
        ID3D12Device *dv = dev;
        dv->lpVtbl->GetCopyableFootprints(dv, d, 0, n, base, L, R, S, &T);
        if (T != UINT64_MAX && T > (64u << 10)) {
            unsigned bw = fmt_is_bc(d->Format) ? 4 : 1;
            uint64_t off = 0;
            for (unsigned i = 0; i < n; i++) {
                off = (off + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1) & ~(uint64_t)(D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1);
                D3D12_PLACED_SUBRESOURCE_FOOTPRINT o = L[i];
                o.Offset = base + off;
                if (i % m < k) {                                   /* left out of the texture */
                    o.Footprint.Width = bw; o.Footprint.Height = bw; o.Footprint.Depth = 1;
                    o.Footprint.RowPitch = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
                    lay[i] = o; if (rows) rows[i] = 0; if (rsz) rsz[i] = 0;
                    off += D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
                } else {
                    lay[i] = o; if (rows) rows[i] = R[i]; if (rsz) rsz[i] = S[i];
                    off += (uint64_t)L[i].Footprint.RowPitch * R[i] * (L[i].Footprint.Depth ? L[i].Footprint.Depth : 1);
                }
            }
            if (total) *total = off;
            g_fp_full += T; g_fp_told += off; g_fp_n++;
            done = 1;
        }
    }
    free(L); free(R); free(S);
    return done;
}
static int g_tex_alloc_ok = 1;
/* What the game places into its own heaps (0.1.50): ~2500 small heaps hold ~1 GB in the world and
   the game's "Tex Usage" grows with them. Kind and texture size, reported with the memory line. */
static _Atomic uint64_t g_pl_mb[3];            /* bytes: textures, buffers, render targets / depth */
static _Atomic unsigned g_pl_n[3], g_pl_side[6], g_pl_mips1;
static void placed_note(void *dev, const D3D12_RESOURCE_DESC *d) {
    ID3D12Device *dv = dev;
    D3D12_RESOURCE_ALLOCATION_INFO info = {0};
    dv->lpVtbl->GetResourceAllocationInfo(dv, &info, 0, 1, d);
    if (info.SizeInBytes == UINT64_MAX) return;
    int k = d->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? 1
          : (d->Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) ? 2 : 0;
    g_pl_mb[k] += info.SizeInBytes; g_pl_n[k]++;
    if (k == 0) {
        uint64_t side = d->Width > d->Height ? d->Width : d->Height;
        int b = side <= 256 ? 0 : side <= 512 ? 1 : side <= 1024 ? 2 : side <= 2048 ? 3 : side <= 4096 ? 4 : 5;
        g_pl_side[b]++;
        if (d->MipLevels == 1) g_pl_mips1++;
    }
}
static void big_report(void);
void br12_placed_report(void) {
    if (g_px_made)
        LOG("d3d12: texture downscaling: %u textures %llu MB -> %llu MB (fewer mips), %u one-mip textures %llu MB -> %llu MB (%u uploads thinned, %u not readable); %u too big left as they are (%llu MB); %u game heaps, %u made for real; packed %u (%u live, %llu MB placed), shared %u",
            g_sh_n, (unsigned long long)(g_sh_before >> 20), (unsigned long long)(g_sh_after >> 20),
            g_sc_n, (unsigned long long)(g_sc_before >> 20), (unsigned long long)(g_sc_after >> 20), g_sc_up, g_sc_miss,
            g_big1_n, (unsigned long long)(g_big1_mb >> 20), g_px_made, g_px_real, g_pack_n, g_pack_live, (unsigned long long)(g_pack_bytes >> 20), g_alias_n);
    if (g_px_made) big_report();
    hu_report();
    LOG("d3d12: not packed: refused %u, needs more than 4 KB alignment %u, over %llu KB %u", g_pack_rej[0], g_pack_rej[1], (unsigned long long)(pack_max_bytes() >> 10), g_pack_rej[2]);
    LOG("d3d12: newer create calls: committed1/2 %u, placed1 %u (hooks %s)", g_new_api[0], g_new_api[1], new_hooks_on() ? "on" : "off");
    if (g_fp_n) LOG("d3d12: texture uploads: %u whole-texture upload layouts gave room only to the mips kept (%llu MB asked for -> %llu MB)",
                    g_fp_n, (unsigned long long)(g_fp_full >> 20), (unsigned long long)(g_fp_told >> 20));
    if (g_th_n) LOG("d3d12: texture uploads: %u one-mip uploads given room only for the stored size (%llu MB asked for -> %llu MB); %llu rows thinned as written, %u copied straight in, %u rows not thinned (other shape), %u copies skipped (outside the upload buffer); found by address %u (%u told the full size), %u odd copies skipped",
                    g_th_n, (unsigned long long)(g_th_full >> 20), (unsigned long long)(g_th_told >> 20), (unsigned long long)g_th_rows, g_th_direct, g_th_crop, g_th_oob,
                    g_th_found, g_th_fixed, g_th_odd);
    if (g_ai_n) LOG("d3d12: texture sizes told to the game: %u size questions answered with the downscaled size (%llu MB asked about, told %llu MB); %u textures placed in a real heap made on their own",
                    g_ai_n, (unsigned long long)(g_ai_full >> 20), (unsigned long long)(g_ai_told >> 20), g_ai_realheap);
    LOG("d3d12: committed textures not downscaled: not 2D %u (%llu MB), MSAA %u (%llu MB), UAV %u (%llu MB), simultaneous %u (%llu MB), non-default heap %u (%llu MB), plain 2D %u (%llu MB)",
        g_ct_why[0], (unsigned long long)(g_ct_why_mb[0] >> 20), g_ct_why[1], (unsigned long long)(g_ct_why_mb[1] >> 20), g_ct_why[2], (unsigned long long)(g_ct_why_mb[2] >> 20),
        g_ct_why[3], (unsigned long long)(g_ct_why_mb[3] >> 20), g_ct_why[4], (unsigned long long)(g_ct_why_mb[4] >> 20), g_ct_why[5], (unsigned long long)(g_ct_why_mb[5] >> 20));
    LOG("d3d12: placed in the game's heaps: textures %u = %llu MB (largest side <=256: %u, 512: %u, 1024: %u, 2048: %u, 4096: %u, more: %u; one mip: %u), buffers %u = %llu MB, render targets/depth %u = %llu MB",
        g_pl_n[0], (unsigned long long)(g_pl_mb[0] >> 20), g_pl_side[0], g_pl_side[1], g_pl_side[2], g_pl_side[3], g_pl_side[4], g_pl_side[5], g_pl_mips1,
        g_pl_n[1], (unsigned long long)(g_pl_mb[1] >> 20), g_pl_n[2], (unsigned long long)(g_pl_mb[2] >> 20));
}
/* the textures left full size although larger than the limit: by format / mips / array size */
typedef struct { uint32_t fmt, mips, arr, n; uint64_t bytes, side; } Big;
static Big g_big[16]; static pthread_mutex_t g_big_mu = PTHREAD_MUTEX_INITIALIZER;
static void big_note(const D3D12_RESOURCE_DESC *d, uint64_t bytes) {
    pthread_mutex_lock(&g_big_mu);
    int k = 0;
    while (k < 16 && g_big[k].n && !(g_big[k].fmt == (uint32_t)d->Format && g_big[k].mips == d->MipLevels && g_big[k].arr == d->DepthOrArraySize)) k++;
    if (k < 16) {
        if (!g_big[k].n) { g_big[k].fmt = d->Format; g_big[k].mips = d->MipLevels; g_big[k].arr = d->DepthOrArraySize; }
        g_big[k].n++; g_big[k].bytes += bytes;
        uint64_t side = d->Width > d->Height ? d->Width : d->Height; if (side > g_big[k].side) g_big[k].side = side;
    }
    pthread_mutex_unlock(&g_big_mu);
}
static void big_report(void) {
    char line[700]; int o = snprintf(line, sizeof line, "d3d12: left full size (format/mips/array: count, MB, largest side):");
    pthread_mutex_lock(&g_big_mu);
    for (int k = 0; k < 16 && g_big[k].n && o < (int)sizeof line - 60; k++)
        o += snprintf(line + o, sizeof line - o, " %u/%u/%u: %u, %llu MB, %llu;", g_big[k].fmt, g_big[k].mips, g_big[k].arr, g_big[k].n,
                      (unsigned long long)(g_big[k].bytes >> 20), (unsigned long long)g_big[k].side);
    pthread_mutex_unlock(&g_big_mu);
    if (g_big[0].n) LOG("%s", line);
}
/* The real heap behind a proxy (made on first use); any other heap is returned as it is. */
void *br12_heap_real(void *dev, void *heap) {
    if (!heap || !g_px_made) return heap;
    pthread_mutex_lock(&g_px_mu);
    Proxy *p = px_find((uintptr_t)heap);
    if (!p) { pthread_mutex_unlock(&g_px_mu); return heap; }
    if (!p->real) {
        ID3D12Device *dv = dev;
        if (!dv) { ID3D12Heap *ph = heap; static const GUID iid_dev = { 0x189819f1, 0x1db6, 0x4b57, { 0xbe, 0x54, 0x18, 0x21, 0x33, 0x9b, 0x85, 0xf7 } };
                   ph->lpVtbl->GetDevice(ph, &iid_dev, (void **)&dv); if (dv) dv->lpVtbl->Release(dv); }
        ID3D12Heap *h = NULL;
        static const GUID iid_heap = { 0x6b3b2502, 0x6e51, 0x45b3, { 0x90, 0xee, 0x98, 0x84, 0x26, 0x5e, 0x8d, 0xf3 } };
        HRESULT r = dv ? dv->lpVtbl->CreateHeap(dv, &p->desc, &iid_heap, (void **)&h) : E_FAIL;
        if (r >= 0 && h) { p->real = h; g_px_real++; br12_mem_heap(&p->desc, 0); }
        else LOG("d3d12: game heap %llu MB (made on demand) failed %#x", (unsigned long long)(p->desc.SizeInBytes >> 20), (unsigned)r);
    }
    void *real = p->real;
    pthread_mutex_unlock(&g_px_mu);
    return real ? real : heap;
}
/* ---- 0.1.70: small-texture packing ----
 * Log cb011781: ~6000 downscaled (4x4) textures grew vkd3d's GPU memory by ~430 MB, ~64 KB each, as
 * committed resources. Here a small plain texture is placed into one of our own 8 MB heaps at 4 KB
 * spacing (D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT) when the driver says it can be: the size and
 * alignment come from GetResourceAllocationInfo with Alignment 4096, so a texture the driver needs 64 KB
 * for is made committed as before. Freed on the resource's final Release; empty heaps are released.
 * RT64_TEX_PACK=0 turns it off. */
#define SLAB_SZ (8u << 20)
#define SLAB_PG 4096u
#define SLAB_NPG (SLAB_SZ / SLAB_PG)
#define SLAB_MAX 256
typedef struct { ID3D12Heap *h; uint8_t used[SLAB_NPG]; unsigned nused; } Slab;
static Slab *g_slab[SLAB_MAX];
static pthread_mutex_t g_slab_mu = PTHREAD_MUTEX_INITIALIZER;
#define SREF_N 65536
typedef struct { uintptr_t res; uint16_t slab, pg, npg; } SlabRef;
static SlabRef g_sref[SREF_N];
/* 0.1.105: the largest texture packed (RT64_TEX_PACK_KB: 64 KB as before 0.1.101, or 1 MB) */
static uint64_t pack_max_bytes(void) { static uint64_t v; if (!v) { const char *e = getenv("RT64_TEX_PACK_KB"); int kb = e ? atoi(e) : 1024; if (kb < 4 || kb > 8192) kb = 1024; v = (uint64_t)kb << 10; } return v; }
static int pack_on(void) { static int v = -1; if (v < 0) { const char *e = getenv("RT64_TEX_PACK"); v = !(e && *e == '0'); } return v; }
/* under g_slab_mu: first fit of npg pages; -1 if none */
static int slab_fit(Slab *sl, unsigned npg) {
    if (SLAB_NPG - sl->nused < npg) return -1;
    for (unsigned i = 0, run = 0; i < SLAB_NPG; i++) {
        run = sl->used[i] ? 0 : run + 1;
        if (run == npg) return (int)(i + 1 - npg);
    }
    return -1;
}
static ID3D12Heap *slab_alloc(ID3D12Device *dv, unsigned npg, unsigned *si, unsigned *pg) {
    ID3D12Heap *h = NULL;
    pthread_mutex_lock(&g_slab_mu);
    int free_i = -1;
    for (unsigned i = 0; i < SLAB_MAX && !h; i++) {
        Slab *sl = g_slab[i];
        if (!sl) { if (free_i < 0) free_i = (int)i; continue; }
        int at = slab_fit(sl, npg);
        if (at >= 0) { memset(sl->used + at, 1, npg); sl->nused += npg; *si = i; *pg = (unsigned)at; h = sl->h; }
    }
    if (!h && free_i >= 0) {
        D3D12_HEAP_DESC hd; memset(&hd, 0, sizeof hd);
        hd.SizeInBytes = SLAB_SZ; hd.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
        hd.Flags = D3D12_HEAP_FLAG_DENY_BUFFERS | D3D12_HEAP_FLAG_DENY_RT_DS_TEXTURES;
        static const GUID iid_heap = { 0x6b3b2502, 0x6e51, 0x45b3, { 0x90, 0xee, 0x98, 0x84, 0x26, 0x5e, 0x8d, 0xf3 } };
        ID3D12Heap *nh = NULL;
        Slab *sl = calloc(1, sizeof *sl);
        if (sl && dv->lpVtbl->CreateHeap(dv, &hd, &iid_heap, (void **)&nh) >= 0 && nh) {
            sl->h = nh; memset(sl->used, 1, npg); sl->nused = npg;
            g_slab[free_i] = sl; *si = (unsigned)free_i; *pg = 0; h = nh;
        } else free(sl);
    }
    pthread_mutex_unlock(&g_slab_mu);
    return h;
}
static void slab_free_locked(unsigned si, unsigned pg, unsigned npg) {
    Slab *sl = si < SLAB_MAX ? g_slab[si] : NULL;
    if (!sl) return;
    memset(sl->used + pg, 0, npg); sl->nused -= npg;
    if (!sl->nused) {               /* keep one empty heap around, release the rest */
        int empties = 0; for (unsigned i = 0; i < SLAB_MAX; i++) if (g_slab[i] && !g_slab[i]->nused) empties++;
        if (empties > 1) { sl->h->lpVtbl->Release(sl->h); free(sl); g_slab[si] = NULL; }
    }
}
static int sref_put(const void *res, unsigned si, unsigned pg, unsigned npg) {
    uintptr_t k = (uintptr_t)res;
    for (unsigned i = px_hash(k) & (SREF_N - 1), n = 0; n < 256; i = (i + 1) & (SREF_N - 1), n++)
        if (g_sref[i].res <= 1) { g_sref[i].res = k; g_sref[i].slab = (uint16_t)si; g_sref[i].pg = (uint16_t)pg; g_sref[i].npg = (uint16_t)npg; return 1; }
    return 0;
}
/* final Release of a packed texture: give its pages back */
static void slab_forget(const void *res) {
    if (!atomic_load_explicit(&g_pack_live, memory_order_relaxed) || !res) return;
    uintptr_t k = (uintptr_t)res;
    pthread_mutex_lock(&g_slab_mu);
    for (unsigned i = px_hash(k) & (SREF_N - 1), n = 0; n < 256; i = (i + 1) & (SREF_N - 1), n++) {
        if (g_sref[i].res == k) {
            slab_free_locked(g_sref[i].slab, g_sref[i].pg, g_sref[i].npg);
            g_sref[i].res = 1; g_pack_live--; break;
        }
        if (!g_sref[i].res) break;
    }
    pthread_mutex_unlock(&g_slab_mu);
}
/* 0.1.72: shared texture memory. On this driver a downscaled texture still needs 64 KB alignment, so the
 * 4 KB packing above rarely applies (log 9b40d7d9: vkd3d "Invalid resource alignment 0x1000"). Textures
 * of 64 KB or less that could not be packed are instead placed, round robin, into one of 64 slots of a
 * single 4 MB heap: they share memory (aliasing), so thousands of them cost 4 MB instead of ~64 KB each.
 * Their contents mix (they are 4x4 colour blobs at this point), which is the price for the memory.
 * RT64_TEX_ALIAS=0 turns it off. */
#define ALIAS_SLOTS 64
static ID3D12Heap *g_alias_heap; static _Atomic unsigned g_alias_next;
static int alias_on(void) { static int v = -1; if (v < 0) { const char *e = getenv("RT64_TEX_ALIAS"); v = !(e && *e == '0'); } return v; }
static HRESULT tex_alias(ID3D12Device *dv, const D3D12_RESOURCE_DESC *d, D3D12_RESOURCE_STATES st, REFIID riid, void **out) {
    if (!alias_on()) return E_FAIL;
    D3D12_RESOURCE_DESC da = *d; da.Alignment = 0;
    D3D12_RESOURCE_ALLOCATION_INFO ai = {0};
    dv->lpVtbl->GetResourceAllocationInfo(dv, &ai, 0, 1, &da);
    if (ai.SizeInBytes == UINT64_MAX || !ai.SizeInBytes || ai.SizeInBytes > D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT ||
        ai.Alignment > D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT) return E_FAIL;
    pthread_mutex_lock(&g_slab_mu);
    if (!g_alias_heap) {
        D3D12_HEAP_DESC hd; memset(&hd, 0, sizeof hd);
        hd.SizeInBytes = (UINT64)ALIAS_SLOTS * D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT; hd.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
        hd.Flags = D3D12_HEAP_FLAG_DENY_BUFFERS | D3D12_HEAP_FLAG_DENY_RT_DS_TEXTURES;
        static const GUID iid_heap = { 0x6b3b2502, 0x6e51, 0x45b3, { 0x90, 0xee, 0x98, 0x84, 0x26, 0x5e, 0x8d, 0xf3 } };
        if (dv->lpVtbl->CreateHeap(dv, &hd, &iid_heap, (void **)&g_alias_heap) < 0) g_alias_heap = NULL;
    }
    ID3D12Heap *h = g_alias_heap;
    pthread_mutex_unlock(&g_slab_mu);
    if (!h) return E_FAIL;
    unsigned slot = atomic_fetch_add(&g_alias_next, 1) % ALIAS_SLOTS;
    HRESULT r = dv->lpVtbl->CreatePlacedResource(dv, h, (UINT64)slot * D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT, &da, st, NULL, riid, out);
    if (r >= 0 && *out) g_alias_n++;
    return r;
}
/* try to place a (downscaled) plain texture into our slabs; < 0 = not packed, make it committed */
static HRESULT tex_pack(ID3D12Device *dv, const D3D12_HEAP_PROPERTIES *hp, const D3D12_RESOURCE_DESC *d,
                        D3D12_RESOURCE_STATES st, REFIID riid, void **out, uint64_t *bytes, int shrunk) {
    if (!hp || hp->Type != D3D12_HEAP_TYPE_DEFAULT || d->Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        d->SampleDesc.Count > 1 || (d->Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                                                D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS)))
        return E_FAIL;
    /* only textures we downscaled share memory: UI and font textures kept at full size stay intact */
    if (!pack_on()) { HRESULT ra = shrunk ? tex_alias(dv, d, st, riid, out) : E_FAIL; if (ra >= 0) *bytes = 0; return ra; }
    D3D12_RESOURCE_DESC ds = *d; ds.Alignment = D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT;
    D3D12_RESOURCE_ALLOCATION_INFO ai = {0};
    dv->lpVtbl->GetResourceAllocationInfo(dv, &ai, 0, 1, &ds);
    /* 0.1.77: vkd3d (port patch) allows 4 KB placement for every plain texture; anything under 64 KB saves memory */
    int why = ai.SizeInBytes == UINT64_MAX || !ai.SizeInBytes ? 0 : ai.Alignment != D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT ? 1
            : ai.SizeInBytes > pack_max_bytes() ? 2 : -1;   /* 0.1.101: up to 1 MB packed at 4 KB (was under 64 KB); 0.1.105: RT64_TEX_PACK_KB */
    if (why >= 0) g_pack_rej[why]++;
    if (why >= 0) {
        HRESULT ra = shrunk ? tex_alias(dv, d, st, riid, out) : E_FAIL;
        if (ra >= 0) *bytes = 0;
        return ra;
    }
    unsigned npg = (unsigned)((ai.SizeInBytes + SLAB_PG - 1) / SLAB_PG), si = 0, pg = 0;
    ID3D12Heap *h = slab_alloc(dv, npg, &si, &pg);
    if (!h) return E_FAIL;
    HRESULT r = dv->lpVtbl->CreatePlacedResource(dv, h, (UINT64)pg * SLAB_PG, &ds, st, NULL, riid, out);
    pthread_mutex_lock(&g_slab_mu);
    if (r < 0 || !*out || !sref_put(*out, si, pg, npg)) {
        slab_free_locked(si, pg, npg);
        pthread_mutex_unlock(&g_slab_mu);
        if (r >= 0 && *out) { IUnknown *u = *out; u->lpVtbl->Release(u); *out = NULL; }
        return E_FAIL;
    }
    g_pack_live++;
    pthread_mutex_unlock(&g_slab_mu);
    g_pack_n++; g_pack_bytes += (uint64_t)npg * SLAB_PG; *bytes = (uint64_t)npg * SLAB_PG;
    return r;
}
/* 0.1.116: the size a plain texture really gets (tex_create's choice: k top mips left out, or a one-mip BC
 * texture stored smaller). 0 = left as it is. */
static int tex_shrunk_desc(const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_DESC *o) {
    if (!tex_max_side() || !desc || desc->Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) return 0;
    if (desc->Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS)) return 0;
    unsigned m = 0, k = shrink_k(desc, &m), sc = 0;
    if (!m) return 0;
    *o = *desc;
    if (k) { o->Width = desc->Width >> k ? desc->Width >> k : 1; o->Height = desc->Height >> k ? desc->Height >> k : 1; o->MipLevels = (UINT16)(m - k); return 1; }
    if (m == 1 && fmt_is_bc(desc->Format) && bc_block_bytes(desc->Format)) {
        unsigned lim = (unsigned)tex_max_side();
        while ((desc->Width >> sc) > lim || (desc->Height >> sc) > lim) sc++;
        while (sc && (((desc->Width >> sc) & 3) || ((desc->Height >> sc) & 3) || (desc->Width >> sc) < 4 || (desc->Height >> sc) < 4)) sc--;
        if (sc) { o->Width = desc->Width >> sc; o->Height = desc->Height >> sc; return 1; }
    }
    return 0;
}
/* 0.1.116 (TJ: "the minimal textures part"): GetResourceAllocationInfo* answers with the size a texture
 * really takes after downscaling, not its full size. The game packs its texture heaps and counts its
 * texture memory ("Tex Usage", 593 MB against a 96 MB budget in log 39f4a1c5, while the real textures
 * took ~35 MB) by these sizes, so it no longer thinks it is far over its texture budget. Such textures
 * never go into a real heap at those sizes: placements into texture heaps become their own resources
 * (proxy heaps, and since 0.1.116 also any real heap, br12_placed_redirect). RT64_TEX_TRUE_SIZE=0 off. */
static int true_size_on(void) {
    static int v = -1;
    /* 0.1.117: OFF by default. 0.1.116 crashed at the menu (log f42edbc9) with the game's own CPU heap broken
     * (TLSF f_141C66340 via aligned alloc f_141C66F60): the game sizes CPU buffers by this answer and then
     * fills them with the texture's file data, which is still full size. RT64_TEX_TRUE_SIZE=1 turns it on. */
    if (v < 0) { const char *e = getenv("RT64_TEX_TRUE_SIZE"); v = e && *e == '1'; }
    return v;
}
const void *br12_alloc_info_descs(const void *descs, unsigned n, size_t stride, void *tmp, unsigned cap) {
    if (!descs || !n || n > cap || !true_size_on() || !tex_max_side()) return descs;
    int any = 0;
    memcpy(tmp, descs, stride * n);
    for (unsigned i = 0; i < n; i++) {
        D3D12_RESOURCE_DESC o;
        const D3D12_RESOURCE_DESC *d = (const D3D12_RESOURCE_DESC *)((const char *)descs + stride * i);
        if (tex_shrunk_desc(d, &o)) { memcpy((char *)tmp + stride * i, &o, sizeof o); any = 1; }
    }
    if (any) g_ai_n++;
    return any ? tmp : descs;
}
void br12_alloc_info_note(uint64_t full, uint64_t told) { g_ai_full += full; g_ai_told += told; }

/* 0.1.132 (TJ: "make the game size the heaps appropriately according to the reduced textures"): what the textures
 * made here cost at the size the game asked for and what they really take (packed / downscaled), over the run.
 * The game's texture streamer counts its textures by the full size (592 MB against its 96 MB budget in TJ's
 * 0.1.131 log), so its budget check (f_1419B2D90, game_budget.c) is scaled by this ratio. */
static _Atomic uint64_t g_tx_full, g_tx_real;
uint64_t br12_tex_full_bytes(void) { return g_tx_full; }
uint64_t br12_tex_real_bytes(void) { return g_tx_real; }
/* Make a plain texture as a committed resource, its k largest mips left out (texture downscaling). */
static HRESULT tex_create(ID3D12Device *dv, const D3D12_HEAP_PROPERTIES *hp, D3D12_HEAP_FLAGS hf, const D3D12_RESOURCE_DESC *desc,
                          D3D12_RESOURCE_STATES st, const D3D12_CLEAR_VALUE *cv, REFIID riid, void **out) {
    unsigned m = 0, k = shrink_k(desc, &m), sc = 0;
    D3D12_RESOURCE_DESC d = *desc;
    d.Alignment = 0;
    if (!g_dev) g_dev = dv;
    if (k) { d.Width = desc->Width >> k ? desc->Width >> k : 1; d.Height = desc->Height >> k ? desc->Height >> k : 1; d.MipLevels = (UINT16)(m - k); }
    else if (m == 1 && fmt_is_bc(desc->Format) && bc_block_bytes(desc->Format)) {   /* arrays too (0.1.54): 102 MB were 2-slice BC1 arrays */
        /* one mip only (the streamer's top-detail textures): stored smaller; uploads are thinned on the CPU */
        unsigned lim = (unsigned)tex_max_side();
        while ((desc->Width >> sc) > lim || (desc->Height >> sc) > lim) sc++;
        while (sc && (((desc->Width >> sc) & 3) || ((desc->Height >> sc) & 3) || (desc->Width >> sc) < 4 || (desc->Height >> sc) < 4)) sc--;
        if (sc) { d.Width = desc->Width >> sc; d.Height = desc->Height >> sc; }
    }
    uint64_t packed = 0;
    HRESULT r = tex_pack(dv, hp, &d, st, riid, out, &packed, k || sc);
    int r_aliased = r >= 0 && !packed;   /* placed into the shared slots: no memory of its own */
    if (r < 0) r = dv->lpVtbl->CreateCommittedResource(dv, hp, hf, &d, st, cv, riid, out);
    if (r < 0 && (k || sc)) { k = 0; sc = 0; d = *desc; d.Alignment = 0; r = dv->lpVtbl->CreateCommittedResource(dv, hp, hf, &d, st, cv, riid, out); }
    if (r < 0 || !out || !*out) { LOG("d3d12: texture %llux%u (%u mips) failed %#x", (unsigned long long)d.Width, d.Height, m, (unsigned)r); return r; }
    D3D12_RESOURCE_ALLOCATION_INFO a0 = {0}, a1 = {0};
    dv->lpVtbl->GetResourceAllocationInfo(dv, &a0, 0, 1, desc);
    dv->lpVtbl->GetResourceAllocationInfo(dv, &a1, 0, 1, &d);
    if (packed || r_aliased) a1.SizeInBytes = packed;
    if (a1.SizeInBytes != UINT64_MAX) { g_mem_committed += a1.SizeInBytes; g_n_committed++; g_mem_ctex += a1.SizeInBytes; }
    t_mem_counted = 1;
    if (a0.SizeInBytes != UINT64_MAX && a1.SizeInBytes != UINT64_MAX) { g_tx_full += a0.SizeInBytes; g_tx_real += a1.SizeInBytes ? a1.SizeInBytes : 4096; }
    if (k || sc) {
        Shr e; e.orig = *desc; e.k = (uint16_t)k; e.m_old = (uint16_t)m; e.m_new = (uint16_t)(m - k); e.sc = (uint8_t)sc;
        if (!sh_put(*out, &e)) {                 /* no room to remember it: make it again at full size */
            IUnknown *u = *out; if (packed) slab_forget(u); u->lpVtbl->Release(u); *out = NULL; packed = 0; r_aliased = 0;
            d = *desc; d.Alignment = 0;
            r = dv->lpVtbl->CreateCommittedResource(dv, hp, hf, &d, st, cv, riid, out);
            a1 = a0; k = 0; sc = 0;
            if (r < 0) return r;
        } else if (k) { g_sh_before += a0.SizeInBytes; g_sh_after += a1.SizeInBytes; g_sh_n++; }
        else { g_sc_before += a0.SizeInBytes; g_sc_after += a1.SizeInBytes; g_sc_n++; }
    }
    if (!k && !sc && (desc->Width > (uint64_t)tex_max_side() || desc->Height > (UINT)tex_max_side()) && desc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
        g_big1_n++; g_big1_mb += a0.SizeInBytes;
        big_note(desc, a0.SizeInBytes);
    }
    return r;
}
/* CreateCommittedResource of a plain texture: downscaled the same way (0 = not ours, the caller makes it) */
int br12_committed_redirect(void *dev, const D3D12_HEAP_PROPERTIES *hp, D3D12_HEAP_FLAGS hf, const D3D12_RESOURCE_DESC *desc,
                            D3D12_RESOURCE_STATES st, const D3D12_CLEAR_VALUE *cv, REFIID riid, void **out, HRESULT *hr) {
    if (fixrt_match(desc) && dev && hp && out) { *hr = fixrt_make(dev, hp, desc, st, cv, riid, out); return 1; }
    if (!tex_max_side() || !desc || !dev || !hp || !out) return 0;
    unsigned m = 0;
    /* 0.1.74: every plain 2D texture, not only those with mips to drop. Log 334585f4: ~7500 of the game's
       8128 committed textures are one-mip textures made here directly (shrink_k 0), so they skipped the
       one-mip downscale, the packing and the shared slots, and each still cost 64 KB (D3D12 total 520 MB). */
    shrink_k(desc, &m);
    if (!m) return 0;
    if (hp->Type == D3D12_HEAP_TYPE_UPLOAD || hp->Type == D3D12_HEAP_TYPE_READBACK ||
        (hp->Type == D3D12_HEAP_TYPE_CUSTOM && hp->CPUPageProperty != D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE)) return 0;
    *hr = tex_create(dev, hp, hf, desc, st, cv, riid, out);
    if (*hr >= 0 && *out) br12_register_iid(*out, riid);
    return 1;
}
int br12_committed_redirect1(void *dev, const D3D12_HEAP_PROPERTIES *hp, D3D12_HEAP_FLAGS hf, const void *desc, D3D12_RESOURCE_STATES st,
                             const D3D12_CLEAR_VALUE *cv, void *prot, REFIID riid, void **out, HRESULT *hr, int desc1) {
    if (prot || !desc) return 0;
    g_new_api[0]++;
    /* RT64_NEW_HOOKS=0 turns the newer-call hooks off (0.1.74 behaviour) */
    if (!new_hooks_on()) return 0;
    if (desc1) {
        const D3D12_RESOURCE_DESC1 *d1 = desc;
        if (d1->SamplerFeedbackMipRegion.Width || d1->SamplerFeedbackMipRegion.Height || d1->SamplerFeedbackMipRegion.Depth) return 0;
    }
    /* D3D12_RESOURCE_DESC1 starts with every field of D3D12_RESOURCE_DESC */
    return br12_committed_redirect(dev, hp, hf, (const D3D12_RESOURCE_DESC *)desc, st, cv, riid, out, hr);
}
/* CreatePlacedResource into the shadow heap: made committed (the atlas at its reduced size). */
int br12_placed_redirect(void *dev, void *heap, UINT64 off, const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES st,
                         const D3D12_CLEAR_VALUE *cv, REFIID riid, void **out, HRESULT *hr) {
    int ours = 0;
    for (int i = 0; i < 4; i++) if (heap && atomic_load(&g_shadow_heap[i]) == (uintptr_t)heap) ours = 1;
    if (!ours && dev && heap && out && fixrt_match(desc)) {   /* 0.1.126: own (smaller) memory, as the atlas */
        D3D12_HEAP_DESC hd; ((ID3D12Heap *)heap)->lpVtbl->GetDesc((ID3D12Heap *)heap, &hd);
        *hr = fixrt_make(dev, &hd.Properties, desc, st, cv, riid, out);
        return 1;
    }
    if (!ours && desc && dev) placed_note(dev, desc);
    if (!ours && desc && dev && heap && g_px_made) {
        pthread_mutex_lock(&g_px_mu);
        Proxy *p = px_find((uintptr_t)heap);
        D3D12_HEAP_DESC hd; ID3D12Heap *real = NULL; int is_px = p != NULL;
        if (p) { hd = p->desc; real = p->real; }
        pthread_mutex_unlock(&g_px_mu);
        if (is_px) {
            ID3D12Device *dv = dev;
            unsigned m = 0, k = shrink_k(desc, &m);
            int plain_tex = desc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && m &&
                            !(desc->Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                                             D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS));
            if (plain_tex) {
                D3D12_HEAP_PROPERTIES hp = hd.Properties;
                *hr = tex_create(dv, &hp, D3D12_HEAP_FLAG_NONE, desc, st, cv, riid, out);
                t_mem_counted = 0;
                if (*hr >= 0 && out && *out) br12_register_iid(*out, riid);
                return 1;
            }
            /* 0.1.65: anything but a render target / depth buffer (buffers in the 16 MB pool pages, 3D and
             * UAV textures, ...) becomes its own committed resource too, so the game's heap is never made
             * at full size for one small resource (121 of 783 texture heaps were made for real, each at
             * its full size). Render targets / depth keep the real heap: the game may alias them on purpose. */
            if (!(desc->Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))) {
                D3D12_HEAP_PROPERTIES hp = hd.Properties;
                D3D12_RESOURCE_DESC d = *desc; d.Alignment = 0;
                const D3D12_CLEAR_VALUE *c = d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? NULL : cv;
                *hr = dv->lpVtbl->CreateCommittedResource(dv, &hp, D3D12_HEAP_FLAG_NONE, &d, st, c, riid, out);
                if (*hr >= 0 && out && *out) {
                    br12_register_iid(*out, riid);
                    if (geo_heap_is((uintptr_t)heap)) geob_add((uintptr_t)*out, d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? d.Width : 0);
                    return 1;
                }
                /* refused (a layout committed resources can't have): fall back to the real heap */
            }
            /* render targets / depth (and anything refused above): into the real heap, made now if it is not there yet */
            if (!real) real = br12_heap_real(dev, heap);
            if (!real || real == heap) { *hr = E_OUTOFMEMORY; return 1; }
            *hr = dv->lpVtbl->CreatePlacedResource(dv, real, off, desc, st, cv, riid, out);
            if (*hr >= 0 && out && *out) br12_register_iid(*out, riid);
            return 1;
        }
    }
    if (!ours && desc && dev && heap && true_size_on()) {
        D3D12_RESOURCE_DESC sd;
        if (tex_shrunk_desc(desc, &sd)) {                  /* the game sized its place by the smaller size: never share a real heap */
            D3D12_HEAP_DESC hd; ((ID3D12Heap *)heap)->lpVtbl->GetDesc((ID3D12Heap *)heap, &hd);
            D3D12_HEAP_PROPERTIES hp = hd.Properties;
            if (hp.Type != D3D12_HEAP_TYPE_UPLOAD && hp.Type != D3D12_HEAP_TYPE_READBACK &&
                !(hp.Type == D3D12_HEAP_TYPE_CUSTOM && hp.CPUPageProperty != D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE)) {
                *hr = tex_create((ID3D12Device *)dev, &hp, D3D12_HEAP_FLAG_NONE, desc, st, cv, riid, out);
                t_mem_counted = 0;
                if (*hr >= 0 && out && *out) br12_register_iid(*out, riid);
                g_ai_realheap++;
                return 1;
            }
        }
    }
    if (!ours && desc) hu_place(dev, (uintptr_t)heap, off, desc);
    if (!ours || !desc) return 0;
    D3D12_RESOURCE_DESC d = *desc;
    int atlas = d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.Width == ATLAS_W && d.Height == ATLAS_H;
    if (atlas) {
        float k = atlas_scale();
        d.Width = (UINT64)(ATLAS_W * k); d.Height = (UINT)(ATLAS_H * k);
    }
    ID3D12Device *dv = dev;
    *hr = dv->lpVtbl->CreateCommittedResource(dv, &g_shadow_heap_props, D3D12_HEAP_FLAG_NONE, &d, st, cv, riid, out);
    if (*hr >= 0 && out && *out) {
        br12_register_iid(*out, riid);
        if (atlas) {
            for (int i = 0; i < 4; i++) { uintptr_t z = 0; if (atomic_compare_exchange_strong(&g_atlas_res[i], &z, (uintptr_t)*out)) break; }
            LOG("d3d12: shadow atlas %ux%u -> %llux%u", ATLAS_W, ATLAS_H, (unsigned long long)d.Width, d.Height);
        }
    } else LOG("d3d12: shadow-heap resource %llux%u failed %#x", (unsigned long long)d.Width, d.Height, (unsigned)*hr);
    return 1;
}
/* 0.1.75: CreatePlacedResource1 (D3D12_RESOURCE_DESC1, used by the game whenever ID3D12Device8 exists) */
int br12_placed_redirect1(void *dev, void *heap, UINT64 off, const void *desc, D3D12_RESOURCE_STATES st,
                          const D3D12_CLEAR_VALUE *cv, REFIID riid, void **out, HRESULT *hr) {
    if (!desc) return 0;
    const D3D12_RESOURCE_DESC1 *d1 = desc;
    if (d1->SamplerFeedbackMipRegion.Width || d1->SamplerFeedbackMipRegion.Height || d1->SamplerFeedbackMipRegion.Depth) return 0;
    g_new_api[1]++;
    if (!new_hooks_on()) return 0;
    return br12_placed_redirect(dev, heap, off, (const D3D12_RESOURCE_DESC *)desc, st, cv, riid, out, hr);
}
/* Subresource indices of a downscaled texture: the game counts mips of the original. A mip that
   was left out has no subresource (-1); copies into it are dropped, barriers on it become no-ops. */
static int64_t sub_map(const Shr *e, UINT s) {
    if (s == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES) return s;
    unsigned mip = s % e->m_old, slice = s / e->m_old;
    if (mip < e->k) return -1;
    return (int64_t)(mip - e->k) + (int64_t)slice * e->m_new;
}
int br12_is_shrunk(void *res) { return sh_find(res) != NULL; }
/* CPU addresses of mapped buffers (upload memory the game copies textures from): Map keeps them */
#define MP_N 8192
static uintptr_t g_mp_key[MP_N]; static uint8_t *g_mp_ptr[MP_N];
static pthread_mutex_t g_mp_mu = PTHREAD_MUTEX_INITIALIZER;
void br12_mapped(void *res, UINT sub, void *ptr) {
    if (!res || !ptr || sub) return;
    uintptr_t k = (uintptr_t)res;
    pthread_mutex_lock(&g_mp_mu);
    for (unsigned i = px_hash(k) & (MP_N - 1), n = 0; n < 64; i = (i + 1) & (MP_N - 1), n++)
        if (g_mp_key[i] == k || g_mp_key[i] <= 1) { if (g_mp_key[i] != k) g_mp_key[i] = k; g_mp_ptr[i] = ptr; break; }
    pthread_mutex_unlock(&g_mp_mu);
}
static uint8_t *mapped_of(const void *res) {
    uintptr_t k = (uintptr_t)res; uint8_t *p = NULL;
    pthread_mutex_lock(&g_mp_mu);
    for (unsigned i = px_hash(k) & (MP_N - 1), n = 0; n < 64; i = (i + 1) & (MP_N - 1), n++) {
        if (g_mp_key[i] == k) { p = g_mp_ptr[i]; break; }
        if (!g_mp_key[i]) break;
    }
    pthread_mutex_unlock(&g_mp_mu);
    return p;
}
static void mapped_forget(const void *res) {
    uintptr_t k = (uintptr_t)res;
    pthread_mutex_lock(&g_mp_mu);
    for (unsigned i = px_hash(k) & (MP_N - 1), n = 0; n < 64; i = (i + 1) & (MP_N - 1), n++) {
        if (g_mp_key[i] == k) { g_mp_key[i] = 1; break; }
        if (!g_mp_key[i]) break;
    }
    pthread_mutex_unlock(&g_mp_mu);
}

/* Upload ring for thinned texture data: 8 MB, persistently mapped; a 1 MB slot is reused only once
   the GPU has surely copied out of it (4 presents and 0.5 s, or 3 s). Anything that does not fit
   goes into a buffer of its own, released the same way later. */
#define RING_MB 8    /* 32 until 0.1.53: thinned uploads are small; bursts get buffers of their own */
static ID3D12Resource *g_ring; static uint8_t *g_ring_p; static uint64_t g_ring_pos;
static unsigned g_slot_frame[RING_MB]; static double g_slot_t[RING_MB]; static uint8_t g_slot_used[RING_MB];
static struct { ID3D12Resource *r; unsigned frame; double t; } g_tmp[256]; static unsigned g_tmp_n;
static pthread_mutex_t g_ring_mu = PTHREAD_MUTEX_INITIALIZER;
static double now_s(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec + ts.tv_nsec / 1e9; }
static int gpu_done(unsigned frame, double t) {
    unsigned f = br12_presents; double n = now_s();
    return (f - frame >= 4 && n - t >= 0.5) || n - t >= 3.0;
}
static ID3D12Resource *upload_buffer(uint64_t size) {
    if (!g_dev) return NULL;
    D3D12_HEAP_PROPERTIES hp = { D3D12_HEAP_TYPE_UPLOAD };
    D3D12_RESOURCE_DESC d = {0};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; d.Width = size; d.Height = 1; d.DepthOrArraySize = 1; d.MipLevels = 1;
    d.Format = DXGI_FORMAT_UNKNOWN; d.SampleDesc.Count = 1; d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    static const GUID iid_res = { 0x696442be, 0xa72e, 0x4059, { 0xbc, 0x79, 0x5b, 0x5c, 0x98, 0x04, 0x0f, 0xad } };
    ID3D12Resource *r = NULL;
    if (g_dev->lpVtbl->CreateCommittedResource(g_dev, &hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &iid_res, (void **)&r) < 0) return NULL;
    return r;
}
/* room for size bytes (512-aligned): returns the buffer and its CPU address / offset */
static ID3D12Resource *ring_alloc(uint64_t size, uint8_t **cpu, uint64_t *off) {
    pthread_mutex_lock(&g_ring_mu);
    for (unsigned i = 0; i < g_tmp_n; ) {            /* release own buffers the GPU is done with */
        if (gpu_done(g_tmp[i].frame, g_tmp[i].t)) { g_tmp[i].r->lpVtbl->Release(g_tmp[i].r); g_tmp[i] = g_tmp[--g_tmp_n]; }
        else i++;
    }
    if (!g_ring) {
        g_ring = upload_buffer((uint64_t)RING_MB << 20);
        if (g_ring) { void *p = NULL; D3D12_RANGE none = { 0, 0 }; if (g_ring->lpVtbl->Map(g_ring, 0, &none, &p) < 0 || !p) { g_ring->lpVtbl->Release(g_ring); g_ring = NULL; } else g_ring_p = p; }
    }
    ID3D12Resource *res = NULL;
    size = (size + 511) & ~511ull;
    if (g_ring && size <= (1u << 20)) {
        uint64_t pos = g_ring_pos;
        if ((pos >> 20) != ((pos + size - 1) >> 20)) pos = ((pos >> 20) + 1) << 20;   /* stay inside one slot */
        if (pos + size > ((uint64_t)RING_MB << 20)) pos = 0;
        unsigned slot = (unsigned)(pos >> 20);
        int fresh_slot = (pos & ((1u << 20) - 1)) == 0;
        if (!fresh_slot || !g_slot_used[slot] || gpu_done(g_slot_frame[slot], g_slot_t[slot])) {
            g_slot_used[slot] = 1; g_slot_frame[slot] = br12_presents; g_slot_t[slot] = now_s();
            g_ring_pos = pos + size; *cpu = g_ring_p + pos; *off = pos; res = g_ring;
        }
    }
    if (!res && g_tmp_n < 256) {
        ID3D12Resource *r = upload_buffer(size);
        void *p = NULL; D3D12_RANGE none = { 0, 0 };
        if (r && r->lpVtbl->Map(r, 0, &none, &p) >= 0 && p) {
            g_tmp[g_tmp_n].r = r; g_tmp[g_tmp_n].frame = br12_presents; g_tmp[g_tmp_n].t = now_s(); g_tmp_n++;
            *cpu = p; *off = 0; res = r;
        } else if (r) r->lpVtbl->Release(r);
    }
    pthread_mutex_unlock(&g_ring_mu);
    return res;
}

/* Thinning jobs: recorded with the copy, run when the command list is submitted (the game's upload
   data is surely complete by then), dropped when the list is reset. */
typedef struct { const uint8_t *sp; uint64_t rowpitch; uint8_t *dst; unsigned pitch, dbx, dby, bs, sc; } Job;
typedef struct { uintptr_t cl; Job *j; unsigned n, cap; } ClJobs;
#define CJ_N 2048
static ClJobs g_cj[CJ_N];
static pthread_mutex_t g_cj_mu = PTHREAD_MUTEX_INITIALIZER;
static ClJobs *cj_get(uintptr_t cl, int make) {        /* under g_cj_mu */
    for (unsigned i = px_hash(cl) & (CJ_N - 1), n = 0; n < CJ_N; i = (i + 1) & (CJ_N - 1), n++) {
        if (g_cj[i].cl == cl) return &g_cj[i];
        if (!g_cj[i].cl) { if (!make) return NULL; g_cj[i].cl = cl; return &g_cj[i]; }
    }
    return NULL;
}
static void job_add(void *cl, const Job *jb) {
    pthread_mutex_lock(&g_cj_mu);
    ClJobs *c = cj_get((uintptr_t)cl, 1);
    if (c) {
        if (c->n == c->cap) { unsigned nc = c->cap ? c->cap * 2 : 16; Job *nj = realloc(c->j, nc * sizeof *nj); if (nj) { c->j = nj; c->cap = nc; } }
        if (c->n < c->cap) c->j[c->n++] = *jb;
    }
    pthread_mutex_unlock(&g_cj_mu);
}
static void job_run(const Job *jb) {
    for (unsigned by = 0; by < jb->dby; by++) {
        const uint8_t *row = jb->sp + (uint64_t)(by << jb->sc) * jb->rowpitch;
        uint8_t *o = jb->dst + (uint64_t)by * jb->pitch;
        if (jb->bs == 8) for (unsigned bx = 0; bx < jb->dbx; bx++) memcpy(o + bx * 8, row + ((uint64_t)bx << jb->sc) * 8, 8);
        else             for (unsigned bx = 0; bx < jb->dbx; bx++) memcpy(o + bx * 16, row + ((uint64_t)bx << jb->sc) * 16, 16);
    }
}
void br12_jobs_reset(void *cl) {
    if (!g_sc_n) return;
    pthread_mutex_lock(&g_cj_mu);
    ClJobs *c = cj_get((uintptr_t)cl, 0);
    if (c) c->n = 0;
    pthread_mutex_unlock(&g_cj_mu);
}
void br12_jobs_execute(UINT n, void *const *lists) {
    if (!g_sc_n || !lists) return;
    pthread_mutex_lock(&g_cj_mu);
    for (UINT i = 0; i < n; i++) {
        ClJobs *c = cj_get((uintptr_t)lists[i], 0);
        if (!c) continue;
        for (unsigned k = 0; k < c->n; k++) job_run(&c->j[k]);
    }
    pthread_mutex_unlock(&g_cj_mu);
}
/* CopyTextureRegion: subresources of mip-dropped textures are remapped; copies into a one-mip texture
   kept at 1/2^sc size are thinned (every 2^sc-th 4x4 block of the game's upload data). Returns 1 to skip. */
int br12_copy_region_fix(void *cl, const D3D12_TEXTURE_COPY_LOCATION **dst, UINT *dx, UINT *dy, const D3D12_TEXTURE_COPY_LOCATION **src,
                         const D3D12_BOX **box, D3D12_TEXTURE_COPY_LOCATION *td, D3D12_TEXTURE_COPY_LOCATION *ts) {
    if (!atomic_load_explicit(&g_sh_live, memory_order_relaxed)) return 0;
    const D3D12_TEXTURE_COPY_LOCATION *D = *dst, *S = *src;
    const Shr *ed = D && D->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX ? sh_find(D->pResource) : NULL;
    const Shr *es = S && S->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX ? sh_find(S->pResource) : NULL;
    if (!ed && !es) return 0;
    unsigned scd = ed ? ed->sc : 0, scs = es ? es->sc : 0;
    if (ed && !ed->sc) {
        int64_t n = sub_map(ed, D->SubresourceIndex);
        if (n < 0) return 1;
        *td = *D; td->SubresourceIndex = (UINT)n; *dst = td;
    }
    if (es && !es->sc) {
        int64_t n = sub_map(es, S->SubresourceIndex);
        if (n < 0) return 1;
        *ts = *S; ts->SubresourceIndex = (UINT)n; *src = ts;
    }
    if (!scd && !scs) return 0;
    if (scd && S && S->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT) {
        /* an upload into a thinned texture */
        const D3D12_SUBRESOURCE_FOOTPRINT *f = &S->PlacedFootprint.Footprint;
        unsigned bs = bc_block_bytes(f->Format);
        /* 0.1.134: the upload room the game was told for the stored size (thin_answer) holds the texture as it is
         * stored: copied straight in. (A full-size upload never has exactly the stored size at the origin.) */
        uint64_t sw = 0;
        { D3D12_RESOURCE_DESC sd; ID3D12Resource *sr = S->pResource; if (sr) { sr->lpVtbl->GetDesc(sr, &sd); if (sd.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) sw = sd.Width; } }
        unsigned tw = (unsigned)(ed->orig.Width >> scd), th = ed->orig.Height >> scd;
        /* 0.1.135: an upload written thin (rt64_tex_thin_row), whatever footprint this copy site was told */
        { uint8_t *mb = mapped_of(S->pResource); D3D12_SUBRESOURCE_FOOTPRINT tf; uintptr_t at = 0, a = mb ? (uintptr_t)(mb + S->PlacedFootprint.Offset) : 0, b0 = 0;
          unsigned si = D->SubresourceIndex;
          if (bs && a && si && si < 64 && g_dev && f->Width == ed->orig.Width && f->Height == ed->orig.Height) {
              /* a later slice told the full-size layout: where slice 0 of that layout would be */
              D3D12_PLACED_SUBRESOURCE_FOOTPRINT fl[64]; UINT64 T = UINT64_MAX;
              g_dev->lpVtbl->GetCopyableFootprints(g_dev, &ed->orig, 0, si + 1, 0, fl, NULL, NULL, &T);
              if (T != UINT64_MAX && fl[si].Offset - fl[0].Offset <= a) b0 = a - (uintptr_t)(fl[si].Offset - fl[0].Offset);
          }
          if (bs && a && thr_take(a, b0, si, &tf, &at)) {
              g_th_found++;
              int whole = !*box || ((*box)->left == 0 && (*box)->top == 0 && (*box)->front == 0 &&
                                    (((*box)->right == tw && (*box)->bottom == th) || ((*box)->right == f->Width && (*box)->bottom == f->Height)));
              if (tf.Format != f->Format || tf.Width != tw || tf.Height != th || *dx || *dy || !whole) { g_th_odd++; return 1; }
              uint64_t off = S->PlacedFootprint.Offset + (uint64_t)(at - a);       /* where the thin data is (a later slice: before a) */
              uint64_t need = off + (uint64_t)(th / 4 - 1) * tf.RowPitch + (uint64_t)(tw / 4) * bs;
              if (sw && need > sw) { g_th_oob++; return 1; }
              if (f->Width != tw || f->Height != th || f->RowPitch != tf.RowPitch) g_th_fixed++;
              *ts = *S; ts->PlacedFootprint.Offset = off; ts->PlacedFootprint.Footprint = tf; *src = ts; *box = NULL;
              g_th_direct++;
              return 0;
          } }
        if (bs && f->Width == tw && f->Height == th && !*dx && !*dy &&
            (!*box || ((*box)->left == 0 && (*box)->top == 0 && (*box)->right == tw && (*box)->bottom == th))) {
            uint64_t need = S->PlacedFootprint.Offset + (uint64_t)(th / 4 - 1) * f->RowPitch + (uint64_t)(tw / 4) * bs;
            if (sw && need > sw) { g_th_oob++; return 1; }
            g_th_direct++;
            return 0;
        }
        uint8_t *base = mapped_of(S->pResource);
        if (!bs || !base) { g_sc_miss++; return 1; }
        /* 0.1.135: told the full size but the data there was written thin: skip it rather than make blobs */
        if (thr_inside((uintptr_t)(base + S->PlacedFootprint.Offset), (uintptr_t)(base + S->PlacedFootprint.Offset) + (uintptr_t)((f->Height + 3) / 4) * f->RowPitch)) { g_th_odd++; return 1; }
        unsigned x0 = 0, y0 = 0, x1 = f->Width, y1 = f->Height;
        if (*box) { x0 = (*box)->left; y0 = (*box)->top; x1 = (*box)->right; y1 = (*box)->bottom; }
        unsigned nbx = (x1 - x0 + 3) / 4, nby = (y1 - y0 + 3) / 4;
        unsigned dbx = nbx >> scd ? nbx >> scd : 1, dby = nby >> scd ? nby >> scd : 1;
        if (sw) {                                                 /* 0.1.134: the thinning reads stay inside the upload buffer */
            uint64_t last = S->PlacedFootprint.Offset + (uint64_t)(y0 / 4 + ((uint64_t)(dby - 1) << scd)) * f->RowPitch + (uint64_t)(x0 / 4 + ((uint64_t)(dbx - 1) << scd)) * bs + bs;
            if (last > sw) { g_th_oob++; return 1; }
        }
        unsigned pitch = (dbx * bs + 255) & ~255u;
        uint8_t *cpu; uint64_t off;
        ID3D12Resource *ring = ring_alloc((uint64_t)pitch * dby, &cpu, &off);
        if (!ring) { g_sc_miss++; return 1; }
        Job jb = { base + S->PlacedFootprint.Offset + (uint64_t)(y0 / 4) * f->RowPitch + (uint64_t)(x0 / 4) * bs,
                   f->RowPitch, cpu, pitch, dbx, dby, bs, scd };
        job_add(cl, &jb);
        ts->pResource = ring; ts->Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        ts->PlacedFootprint.Offset = off;
        ts->PlacedFootprint.Footprint.Format = f->Format; ts->PlacedFootprint.Footprint.Width = dbx * 4;
        ts->PlacedFootprint.Footprint.Height = dby * 4; ts->PlacedFootprint.Footprint.Depth = 1;
        ts->PlacedFootprint.Footprint.RowPitch = pitch;
        *src = ts; *box = NULL;
        *dx = (*dx >> scd) & ~3u; *dy = (*dy >> scd) & ~3u;
        g_sc_up++;
        return 0;
    }
    if (scd && scs == scd) {                      /* thinned to thinned, same scale: coordinates scaled */
        static __thread D3D12_BOX b2;
        if (*box) { b2 = **box; b2.left >>= scd; b2.top >>= scd; b2.right >>= scd; b2.bottom >>= scd; *box = &b2; }
        *dx >>= scd; *dy >>= scd;
        return 0;
    }
    return 1;                                     /* thinned and full size mixed: nothing sensible to copy */
}
/* CopyResource with a downscaled texture on either side: copied mip by mip where both have it */
int br12_copy_resource_fix(void *cl, void *dst, void *src) {
    const Shr *ed = sh_find(dst), *es = sh_find(src);
    if (!ed && !es) return 0;
    if (ed && es && ed->k == es->k && ed->m_old == es->m_old && ed->sc == es->sc) return 0;    /* same shape */
    if ((ed && ed->sc) || (es && es->sc)) return 1;                 /* a thinned one-mip texture and another shape: skipped */
    ID3D12GraphicsCommandList *l = cl;
    ID3D12Resource *rd = dst, *rs = src;
    D3D12_RESOURCE_DESC dd, ds;
    rd->lpVtbl->GetDesc(rd, &dd); rs->lpVtbl->GetDesc(rs, &ds);    /* the real (downscaled) shapes */
    unsigned md = ed ? ed->m_old : (dd.MipLevels ? dd.MipLevels : 1), ms = es ? es->m_old : (ds.MipLevels ? ds.MipLevels : 1);
    unsigned m = md < ms ? md : ms, slices = dd.DepthOrArraySize < ds.DepthOrArraySize ? dd.DepthOrArraySize : ds.DepthOrArraySize;
    for (unsigned sl = 0; sl < slices; sl++)
        for (unsigned mip = 0; mip < m; mip++) {
            unsigned kd = ed ? ed->k : 0, ks = es ? es->k : 0;
            if (mip < kd || mip < ks) continue;
            D3D12_TEXTURE_COPY_LOCATION a = { rd, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX }, b = { rs, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
            a.SubresourceIndex = (mip - kd) + sl * (ed ? ed->m_new : md);
            b.SubresourceIndex = (mip - ks) + sl * (es ? es->m_new : ms);
            l->lpVtbl->CopyTextureRegion(l, &a, 0, 0, 0, &b, NULL);
        }
    return 1;
}
static __thread D3D12_RESOURCE_BARRIER *t_bar; static __thread unsigned t_bar_n;
const D3D12_RESOURCE_BARRIER *br12_barriers_fix(UINT n, const D3D12_RESOURCE_BARRIER *b) {
    if (!b || !n || !atomic_load_explicit(&g_sh_live, memory_order_relaxed)) return b;
    D3D12_RESOURCE_BARRIER *o = NULL;
    for (UINT i = 0; i < n; i++) {
        if (b[i].Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION || b[i].Transition.Subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES) continue;
        const Shr *e = sh_find(b[i].Transition.pResource);
        if (!e) continue;
        if (!o) {
            if (t_bar_n < n) { free(t_bar); t_bar_n = n < 64 ? 64 : n; t_bar = malloc(t_bar_n * sizeof *t_bar); }
            if (!t_bar) { t_bar_n = 0; return b; }
            memcpy(t_bar, b, n * sizeof *b); o = t_bar;
        }
        int64_t m = sub_map(e, b[i].Transition.Subresource);
        if (m >= 0) o[i].Transition.Subresource = (UINT)m;
        else {                                                    /* a left-out mip: a harmless global UAV barrier instead */
            memset(&o[i], 0, sizeof o[i]); o[i].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; o[i].UAV.pResource = NULL;
        }
    }
    return o ? o : b;
}
const D3D12_SHADER_RESOURCE_VIEW_DESC *br12_srv_fix(void *res, const D3D12_SHADER_RESOURCE_VIEW_DESC *d, D3D12_SHADER_RESOURCE_VIEW_DESC *t) {
    const Shr *e = sh_find(res);
    if (!e || !d) return d;
    UINT *mdm, *mips; FLOAT *minlod;
    *t = *d;
    switch (d->ViewDimension) {
    case D3D12_SRV_DIMENSION_TEXTURE2D: mdm = &t->Texture2D.MostDetailedMip; mips = &t->Texture2D.MipLevels; minlod = &t->Texture2D.ResourceMinLODClamp; break;
    case D3D12_SRV_DIMENSION_TEXTURE2DARRAY: mdm = &t->Texture2DArray.MostDetailedMip; mips = &t->Texture2DArray.MipLevels; minlod = &t->Texture2DArray.ResourceMinLODClamp; break;
    case D3D12_SRV_DIMENSION_TEXTURECUBE: mdm = &t->TextureCube.MostDetailedMip; mips = &t->TextureCube.MipLevels; minlod = &t->TextureCube.ResourceMinLODClamp; break;
    case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY: mdm = &t->TextureCubeArray.MostDetailedMip; mips = &t->TextureCubeArray.MipLevels; minlod = &t->TextureCubeArray.ResourceMinLODClamp; break;
    default: return d;
    }
    unsigned k = e->k, top = *mdm;
    unsigned last = *mips == (UINT)-1 ? e->m_old : top + *mips;          /* one past the last mip the view uses */
    if (last > e->m_old) last = e->m_old;
    unsigned ntop = top > k ? top - k : 0, nlast = last > k ? last - k : 1;
    if (nlast <= ntop) nlast = ntop + 1;
    *mdm = ntop;
    *mips = *mips == (UINT)-1 ? (UINT)-1 : nlast - ntop;
    *minlod = *minlod > (FLOAT)k ? *minlod - (FLOAT)k : 0.0f;
    if (!d->Format) t->Format = e->orig.Format;
    return t;
}
/* per command list: the game's own (unscaled) viewports and scissors, and whether the atlas is bound */
typedef struct { unsigned nvp, nsc; D3D12_VIEWPORT vp[16]; D3D12_RECT sc[16]; unsigned char atlas, fix; } ClRs;   /* fix: 0.1.126 fixed 1080p target bound */
static ClRs g_clrs[1024];
static void rs_emit(void *cl, ClRs *s) {
    ID3D12GraphicsCommandList *l = cl;
    float k = s->atlas ? atlas_scale() : s->fix ? fixrt_scale() : 1.0f;
    if (s->nvp) {
        D3D12_VIEWPORT v[16];
        for (unsigned i = 0; i < s->nvp; i++) { v[i] = s->vp[i]; v[i].TopLeftX *= k; v[i].TopLeftY *= k; v[i].Width *= k; v[i].Height *= k; }
        l->lpVtbl->RSSetViewports(l, s->nvp, v);
    }
    if (s->nsc) {
        D3D12_RECT r[16];
        for (unsigned i = 0; i < s->nsc; i++) {
            r[i].left = (LONG)(s->sc[i].left * k); r[i].top = (LONG)(s->sc[i].top * k);
            r[i].right = (LONG)(s->sc[i].right * k + 0.999f); r[i].bottom = (LONG)(s->sc[i].bottom * k + 0.999f);
        }
        l->lpVtbl->RSSetScissorRects(l, s->nsc, r);
    }
}
static void atlas_bind(void *cl, int c, int atlas) {
    if (atlas_scale() == 1.0f) return;
    ClRs *s = &g_clrs[c];
    if (s->atlas == (unsigned char)atlas) return;
    s->atlas = (unsigned char)atlas;
    rs_emit(cl, s);
}
/* RSSetViewports / RSSetScissorRects: remember the game's values; pass scaled ones while the atlas is bound.
   Return 1 if the call was made here. */
static void cube_vp_note(void *cl, unsigned n, const D3D12_VIEWPORT *v);
int br12_rs_viewports(void *cl, unsigned n, const D3D12_VIEWPORT *v) {
    extern int rt64_shadow_q;
    cube_vp_note(cl, n, v);
    if ((rt64_shadow_q == 2 && !rt64_fixrt_q) || !v || n > 16) return 0;
    int c = scl_slot((uintptr_t)cl); if (c < 0) return 0;
    ClRs *s = &g_clrs[c]; s->nvp = n; memcpy(s->vp, v, n * sizeof *v);
    if (!s->atlas && !s->fix) return 0;
    unsigned nsc = s->nsc; s->nsc = 0; rs_emit(cl, s); s->nsc = nsc;
    return 1;
}
int br12_rs_scissors(void *cl, unsigned n, const D3D12_RECT *r) {
    extern int rt64_shadow_q;
    if ((rt64_shadow_q == 2 && !rt64_fixrt_q) || !r || n > 16) return 0;
    int c = scl_slot((uintptr_t)cl); if (c < 0) return 0;
    ClRs *s = &g_clrs[c]; s->nsc = n; memcpy(s->sc, r, n * sizeof *r);
    if (!s->atlas && !s->fix) return 0;
    unsigned nvp = s->nvp; s->nvp = 0; rs_emit(cl, s); s->nvp = nvp;
    return 1;
}
void br12_rs_reset(void *cl) {
    int c = scl_slot((uintptr_t)cl); if (c < 0) return;
    g_clrs[c].nvp = g_clrs[c].nsc = 0; g_clrs[c].atlas = 0; g_clrs[c].fix = 0;
}
/* clear rects on the atlas DSV are scaled too (tmp holds up to 16) */
const D3D12_RECT *br12_clear_rects(size_t dsv, unsigned n, const D3D12_RECT *r, D3D12_RECT *tmp);
#define SDSV_N 4096
static _Atomic size_t g_sdsv_key[SDSV_N];
static _Atomic unsigned char g_sdsv_shadow[SDSV_N], g_sdsv_cleared[SDSV_N], g_sdsv_atlas[SDSV_N];
static _Atomic uintptr_t g_scl_key[1024];
static _Atomic unsigned char g_scl_on[1024];
static _Atomic unsigned long long g_shadow_skipped_draws, g_shadow_skipped_clears;
static int sdsv_slot(size_t h, int add) {
    unsigned i = (unsigned)((h >> 4) * 0x9E3779B1u) & (SDSV_N - 1);
    for (unsigned n = 0; n < SDSV_N; n++, i = (i + 1) & (SDSV_N - 1)) {
        size_t k = atomic_load_explicit(&g_sdsv_key[i], memory_order_acquire);
        if (k == h) return (int)i;
        if (!k) {
            if (!add) return -1;
            size_t z = 0;
            if (atomic_compare_exchange_strong(&g_sdsv_key[i], &z, h) || z == h) return (int)i;
        }
    }
    return -1;
}
static int scl_slot(uintptr_t cl) {
    unsigned i = (unsigned)((cl >> 4) * 0x9E3779B1u) & 1023;
    for (unsigned n = 0; n < 1024; n++, i = (i + 1) & 1023) {
        uintptr_t k = atomic_load_explicit(&g_scl_key[i], memory_order_acquire);
        if (k == cl) return (int)i;
        if (!k) { uintptr_t z = 0; if (atomic_compare_exchange_strong(&g_scl_key[i], &z, cl) || z == cl) return (int)i; }
    }
    return -1;
}
void br12_dsv_created(void *res, size_t handle) {
    extern int rt64_shadow_q;
    if (rt64_shadow_q == 2 || !handle) return;
    int shadow = 0;
    if (res) {
        D3D12_RESOURCE_DESC d; memset(&d, 0, sizeof d);
        ((ID3D12Resource *)res)->lpVtbl->GetDesc((ID3D12Resource *)res, &d);
        shadow = d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.Width == d.Height && d.Width >= 1024;
    }
    if (res && br12_is_atlas(res)) shadow = 1;
    int i = sdsv_slot(handle, 1);
    if (i < 0) return;
    atomic_store(&g_sdsv_atlas[i], (unsigned char)(res && br12_is_atlas(res)));
    if (atomic_exchange(&g_sdsv_shadow[i], (unsigned char)shadow) != shadow || !shadow) atomic_store(&g_sdsv_cleared[i], 0);
}
/* ---- 0.1.103: skip tiny meshes in the scene pass (TJ: "don't render small items") ----
 * With geometry at 768 MB the game drew 1000-2000 meshes a frame (4-16 fps). In the scene (G-buffer) pass,
 * the one with 3 render targets, indexed draws whose mesh has fewer than N indices per instance are
 * skipped: small props at their lowest detail. Meshes of 36 indices or fewer (boxes, quads: the game's
 * stand-ins and billboards) are always kept. N: RT64_TINY, 0 = off.
 * Every 20 s the log gives the scene pass's mesh sizes and what was skipped, to tune N. */
static _Atomic unsigned char g_scl_nrt[1024];
static int g_tiny = -1;
static _Atomic unsigned long long g_tiny_hist[8], g_tiny_skip, g_tiny_seen, g_box_skip;
static int g_noboxes = -1;   /* 0.1.104 (TJ: "include the box in the not render bit"): 36-index meshes (box stand-ins) skipped too */
static _Atomic long long g_tiny_last;
static void tiny_report(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    long long now = ts.tv_sec, last = atomic_load(&g_tiny_last);
    if (!last) { atomic_compare_exchange_strong(&g_tiny_last, &last, now); return; }
    if (now - last < 20 || !atomic_compare_exchange_strong(&g_tiny_last, &last, now)) return;
    unsigned long long h[8]; for (int i = 0; i < 8; i++) h[i] = atomic_exchange(&g_tiny_hist[i], 0);
    unsigned long long sk = atomic_exchange(&g_tiny_skip, 0), seen = atomic_exchange(&g_tiny_seen, 0), bx = atomic_exchange(&g_box_skip, 0);
    LOG("d3d12: scene pass meshes in %lld s (indices per instance): <=36 %llu, <96 %llu, <192 %llu, <384 %llu, <768 %llu, <1536 %llu, <3072 %llu, more %llu; skipped %llu small + %llu boxes of %llu (tiny %d)",
        now - last, h[0], h[1], h[2], h[3], h[4], h[5], h[6], h[7], sk, bx, seen, g_tiny);
}
int br12_skip_tiny(void *cl, unsigned idx) {
    if (g_tiny < 0) { const char *e = getenv("RT64_TINY"); g_tiny = e ? atoi(e) : 192; if (g_tiny < 0) g_tiny = 0;
                      LOG("d3d12: scene pass: meshes under %d indices are skipped (36 or fewer always kept; RT64_TINY, 0 = off)", g_tiny); }
    if (g_noboxes < 0) { const char *e = getenv("RT64_NOBOXES"); g_noboxes = !(e && *e == '0');
                         LOG("d3d12: scene pass: box stand-ins (36 indices) %s", g_noboxes ? "skipped" : "drawn"); }
    int c = scl_slot((uintptr_t)cl);
    if (c < 0 || atomic_load_explicit(&g_scl_nrt[c], memory_order_relaxed) != 3) return 0;
    int b = idx <= 36 ? 0 : idx < 96 ? 1 : idx < 192 ? 2 : idx < 384 ? 3 : idx < 768 ? 4 : idx < 1536 ? 5 : idx < 3072 ? 6 : 7;
    atomic_fetch_add_explicit(&g_tiny_hist[b], 1, memory_order_relaxed);
    if ((atomic_fetch_add_explicit(&g_tiny_seen, 1, memory_order_relaxed) & 1023) == 0) tiny_report();
    if (idx == 36 && g_noboxes) { atomic_fetch_add_explicit(&g_box_skip, 1, memory_order_relaxed); return 1; }
    if (idx <= 36 || (int)idx >= g_tiny) return 0;
    atomic_fetch_add_explicit(&g_tiny_skip, 1, memory_order_relaxed);
    return 1;
}

void br12_om_set(void *cl, unsigned nrt, size_t dsv) {
    extern int rt64_shadow_q;
    { int c0 = scl_slot((uintptr_t)cl); if (c0 >= 0) atomic_store_explicit(&g_scl_nrt[c0], (unsigned char)(nrt > 255 ? 255 : nrt), memory_order_relaxed); }
    if (rt64_shadow_q == 2) return;
    int on = 0, atlas = 0;
    if (dsv) { int i = sdsv_slot(dsv, 0); if (i >= 0) { on = nrt == 0 && g_sdsv_shadow[i]; atlas = g_sdsv_atlas[i]; } }
    int c = scl_slot((uintptr_t)cl);
    if (c < 0) return;
    atomic_store_explicit(&g_scl_on[c], (unsigned char)(rt64_no_shadows && on), memory_order_relaxed);
    atlas_bind(cl, c, atlas);
}
static void shadow_skip_note(void) {
    static _Atomic int said;
    if (!atomic_exchange(&said, 1)) LOG("d3d12: shadows off: skipping shadow-map draws and repeat clears");
}
static int cube_skip(void *cl);
int br12_skip_draw(void *cl) {
    if (br12_apso_skip(cl)) return 1;          /* 0.1.112: its pipeline is still being built (d3d12_asyncpso.c) */
    if (cube_skip(cl)) return 1;
    if (!rt64_no_shadows) return 0;
    int c = scl_slot((uintptr_t)cl);
    if (c < 0 || !atomic_load_explicit(&g_scl_on[c], memory_order_relaxed)) return 0;
    g_shadow_skipped_draws++; shadow_skip_note();
    return 1;
}
int br12_skip_dsv_clear(void *cl, size_t handle) {
    (void)cl;
    if (!rt64_no_shadows || !handle) return 0;
    int i = sdsv_slot(handle, 0);
    if (i < 0 || !g_sdsv_shadow[i]) return 0;
    if (!atomic_exchange(&g_sdsv_cleared[i], 1)) return 0;      /* the first clear goes through */
    g_shadow_skipped_clears++; shadow_skip_note();
    return 1;
}

const D3D12_RECT *br12_clear_rects(size_t dsv, unsigned n, const D3D12_RECT *r, D3D12_RECT *tmp) {
    extern int rt64_shadow_q;
    if (rt64_shadow_q == 2 || !r || !n || n > 16 || !dsv) return r;
    int i = sdsv_slot(dsv, 0);
    if (i < 0 || !g_sdsv_atlas[i]) return r;
    float k = atlas_scale();
    for (unsigned j = 0; j < n; j++) {
        tmp[j].left = (LONG)(r[j].left * k); tmp[j].top = (LONG)(r[j].top * k);
        tmp[j].right = (LONG)(r[j].right * k + 0.999f); tmp[j].bottom = (LONG)(r[j].bottom * k + 0.999f);
    }
    return tmp;
}


/* ---- cubemap draws off (0.1.62; user 16:04: "Skip cubemap draws")
 * Log 5d880ac7: after the story's lighting change the game re-renders its reflection cubemaps:
 * viewports 384x384/192x192/96x96/48x48/16x16 (the probe size follows the render width), ~19 four-
 * target passes per frame, up to 75 ms of GPU time. A draw is skipped when render targets are
 * bound and either the viewport is square (16..1024; shadow passes bind no render target and are
 * handled above) or the first render target view belongs to a cube texture (square, array size a
 * multiple of 6). RT64_TW_CUBE=1 turns it off (br12_cube_off). */
int br12_cube_off(void);
static _Atomic unsigned char g_cb_sqvp[1024], g_cb_rt[1024], g_cb_nrt[1024];
static _Atomic unsigned long long g_cube_draws;
#define CRTV_N 8192
static _Atomic size_t g_crtv_key[CRTV_N]; static _Atomic unsigned char g_crtv_cube[CRTV_N], g_crtv_fix[CRTV_N];
static int crtv_slot(size_t h, int add) {
    unsigned i = (unsigned)((h >> 4) * 0x9E3779B1u) & (CRTV_N - 1);
    for (unsigned n = 0; n < CRTV_N; n++, i = (i + 1) & (CRTV_N - 1)) {
        size_t k = atomic_load_explicit(&g_crtv_key[i], memory_order_acquire);
        if (k == h) return (int)i;
        if (!k) { if (!add) return -1; size_t z = 0; if (atomic_compare_exchange_strong(&g_crtv_key[i], &z, h) || z == h) return (int)i; }
    }
    return -1;
}
void br12_rtv_created(void *res, size_t handle) {
    if (!handle) return;
    int cube = 0, fix = fixrt_is(res);
    if (res) {
        D3D12_RESOURCE_DESC d; memset(&d, 0, sizeof d);
        ((ID3D12Resource *)res)->lpVtbl->GetDesc((ID3D12Resource *)res, &d);
        cube = d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.Width == d.Height && d.DepthOrArraySize >= 6 && d.DepthOrArraySize % 6 == 0;
    }
    int i = crtv_slot(handle, cube || fix);       /* only cube / fixed-target views are added; others clear an old entry */
    if (i >= 0) { atomic_store(&g_crtv_cube[i], (unsigned char)cube); atomic_store(&g_crtv_fix[i], (unsigned char)fix); }
}
/* 0.1.126: clear rects on a fixed 1080p target view, scaled like its viewports */
const D3D12_RECT *br12_clear_rtv_rects(size_t rtv, unsigned n, const D3D12_RECT *r, D3D12_RECT *tmp) {
    if (!rt64_fixrt_q || !r || !n || n > 16 || !rtv) return r;
    int i = crtv_slot(rtv, 0);
    if (i < 0 || !g_crtv_fix[i]) return r;
    float k = fixrt_scale();
    for (unsigned j = 0; j < n; j++) {
        tmp[j].left = (LONG)(r[j].left * k); tmp[j].top = (LONG)(r[j].top * k);
        tmp[j].right = (LONG)(r[j].right * k + 0.999f); tmp[j].bottom = (LONG)(r[j].bottom * k + 0.999f);
    }
    return tmp;
}
void br12_om_cube(void *cl, unsigned nrt, const D3D12_CPU_DESCRIPTOR_HANDLE *rtv) {
    int c = scl_slot((uintptr_t)cl); if (c < 0) return;
    int cube = 0, fix = 0;
    if (nrt && rtv) { int i = crtv_slot(rtv[0].ptr, 0); cube = i >= 0 && g_crtv_cube[i]; fix = i >= 0 && g_crtv_fix[i]; }
    if (rt64_fixrt_q && g_clrs[c].fix != (unsigned char)fix) { g_clrs[c].fix = (unsigned char)fix; rs_emit(cl, &g_clrs[c]); }
    atomic_store_explicit(&g_cb_nrt[c], (unsigned char)(nrt > 255 ? 255 : nrt), memory_order_relaxed);
    atomic_store_explicit(&g_cb_rt[c], (unsigned char)cube, memory_order_relaxed);
}
static void cube_vp_note(void *cl, unsigned n, const D3D12_VIEWPORT *v) {
    int c = scl_slot((uintptr_t)cl); if (c < 0) return;
    int sq = n && v && v[0].Width == v[0].Height && v[0].Width >= 16.0f && v[0].Width <= 1024.0f;
    atomic_store_explicit(&g_cb_sqvp[c], (unsigned char)sq, memory_order_relaxed);
}
void br12_cube_reset(void *cl) {
    int c = scl_slot((uintptr_t)cl); if (c < 0) return;
    g_cb_sqvp[c] = 0; g_cb_rt[c] = 0; g_cb_nrt[c] = 0;
}
unsigned long long br12_cube_draws(void) { return g_cube_draws; }
static int cube_skip(void *cl) {
    if (!br12_cube_off()) return 0;
    int c = scl_slot((uintptr_t)cl); if (c < 0) return 0;
    if (!atomic_load_explicit(&g_cb_nrt[c], memory_order_relaxed)) return 0;
    /* 0.1.65: only real cube render targets (square, array size a multiple of 6). The 0.1.62 square-viewport
     * rule also caught other square passes (atlas tiles such as distant-building stand-ins): buildings drawn
     * as plain boxes or see-through. g_cb_sqvp is still tracked but no longer decides. */
    if (!atomic_load_explicit(&g_cb_rt[c], memory_order_relaxed)) return 0;
    if (!g_cube_draws++) LOG("d3d12: cubemaps off: skipping draws into cube render targets");
    return 1;
}

/* ---- 0.1.100: how much of each big CBV/SRV/UAV descriptor table the game really writes ----
   The game makes shader-visible tables of 1,000,000 entries (the per-frame ones are cut to 262,144
   in tools/lift64/lift64.py; one more stays at 1,000,000). Each entry costs GPU memory (64 bytes on
   Turnip) plus vkd3d bookkeeping. Every view the game makes and every descriptor copy goes through
   the thunks, which report the destination here; the highest entry written per table is logged
   with the memory line when it has grown, so the tables can be cut to what is used. */
#define DESC_BIG 100000u
typedef struct { uintptr_t start; uint32_t inc, n, flags; _Atomic uint32_t hi; _Atomic uint64_t writes; } DescHeap;
static DescHeap g_dh[32]; static _Atomic unsigned g_dh_n; static uint32_t g_dh_logged[32];
void br12_desc_heap_made(void *dev, void *heap, const D3D12_DESCRIPTOR_HEAP_DESC *d) {
    if (!d || !heap || !dev || d->Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || d->NumDescriptors < DESC_BIG) return;
    ID3D12DescriptorHeap *h = heap; ID3D12Device *dv = dev;
    D3D12_CPU_DESCRIPTOR_HANDLE st;
    h->lpVtbl->GetCPUDescriptorHandleForHeapStart(h, &st);   /* vkd3d-proton headers: aggregate returned through a pointer */
    unsigned i = atomic_fetch_add(&g_dh_n, 1);
    if (i >= 32) return;
    g_dh[i].inc = dv->lpVtbl->GetDescriptorHandleIncrementSize(dv, d->Type);
    g_dh[i].n = d->NumDescriptors; g_dh[i].flags = d->Flags;
    __atomic_store_n(&g_dh[i].start, (uintptr_t)st.ptr, __ATOMIC_RELEASE);
    LOG("d3d12: descriptor table %u: %u entries%s, %u bytes per handle step", i, d->NumDescriptors,
        (d->Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) ? " (shader-visible)" : " (CPU only)", g_dh[i].inc);
}
void br12_desc_note(SIZE_T ptr, UINT count) {
    unsigned n = atomic_load(&g_dh_n); if (n > 32) n = 32;
    for (unsigned i = 0; i < n; i++) {
        uintptr_t s = __atomic_load_n(&g_dh[i].start, __ATOMIC_ACQUIRE);
        if (!s || !g_dh[i].inc || (uintptr_t)ptr < s) continue;
        uint64_t idx = ((uintptr_t)ptr - s) / g_dh[i].inc;
        if (idx >= g_dh[i].n) continue;
        uint32_t end = (uint32_t)(idx + (count ? count : 1)), cur = atomic_load(&g_dh[i].hi);
        while (end > cur && !atomic_compare_exchange_weak(&g_dh[i].hi, &cur, end)) {}
        atomic_fetch_add(&g_dh[i].writes, 1);
        return;
    }
}
void br12_desc_report(void) {
    unsigned n = atomic_load(&g_dh_n); if (n > 32) n = 32;
    for (unsigned i = 0; i < n; i++) {
        uint32_t hi = atomic_load(&g_dh[i].hi);
        if (hi == g_dh_logged[i]) continue;
        g_dh_logged[i] = hi;
        LOG("d3d12: descriptor table %u: highest entry written %u of %u (%.1f%%), %llu writes", i, hi, g_dh[i].n,
            100.0 * hi / g_dh[i].n, (unsigned long long)atomic_load(&g_dh[i].writes));
    }
}
