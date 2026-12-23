/* D3D11/DXGI for the 64-bit runtime: the game's COM calls reach dxvk-native.
 *
 * ---- The problem ----
 * Lifted code calls COM methods as Win64 calls through vtables
 * (`call [vtbl + slot*8]`, this in rcx, floats in xmm0-3, the rest on the
 * stack). dxvk-native's objects are host C++ objects: STDMETHODCALLTYPE is
 * empty in its headers, so their vtables use the host ABI (SysV on Linux and
 * Android). The game can't be handed dxvk objects directly.
 *
 * ---- Wrappers ----
 * The game gets a wrapper per dxvk interface pointer:
 *     BrWrap { vtbl (guest-visible array of thunk VAs), host (dxvk object), ... }
 * The thunks live in the pseudo-module "d3d11_vt" (never LoadLibrary'd), are
 * generated per method by tools/comgen/comgen.py (d3d11_thunks.c) and take the
 * guest CPU (registered with W64_FLOAT_ARGS): they read the Win64 arguments,
 * translate interface pointers (wrapper <-> dxvk object, arrays included),
 * HWNDs and wide strings, call the dxvk object through its C vtable, and wrap
 * returned objects. The same scheme as the audio layer (xaudio2.c).
 *
 * Identity: one wrapper per dxvk interface pointer (a hash map), so the game
 * sees the same pointer for the same object every time (it compares them).
 * Its vtable is the most-derived interface that the dxvk object answers on that
 * same pointer (ID3D11Device -> ID3D11Device5 ...), found by QueryInterface once
 * per dxvk C++ class (cached by the object's host vtable pointer), so every
 * method the game may call after a QueryInterface is in it. Wrappers of one COM
 * object share its identity (its IUnknown pointer) and are freed together when
 * a Release returns 0.
 *
 * Struct layouts: the dxvk-native headers' structs match Windows x64 byte for
 * byte (checked with clang record-layout dumps for x86_64-linux and
 * x86_64-pc-windows-msvc: 214 of 220 identical), except the six with WCHAR
 * strings (wchar_t is 4 bytes on Linux/Android): DXGI_ADAPTER_DESC/1/2/3 and
 * DXGI_OUTPUT_DESC/1, translated by the GetDesc overrides below.
 *
 * Port policy (see IMPORTS.md and the project notes): D3D11 only (d3d12.dll is
 * absent, dynload.c), no exclusive fullscreen (SetFullscreenState pretends),
 * no HDR (only sRGB/709 colour space reported), debug layers stripped.
 */
#include "d3d11_br.h"
#include "d3d11_ifaces.h"
#include <pthread.h>
#include <stdlib.h>
#include <stdarg.h>
#include <wchar.h>
#include <stddef.h>

void *u32_backend_window(void *hwnd);                    /* user32.h (HWND -> SDL_Window *) */
extern void (*k32_thread_attach)(size_t) __attribute__((weak));
extern void *k32_self(void) __attribute__((weak));
void br_log(const char *fmt, ...) __attribute__((weak, format(printf, 1, 2)));   /* host test override */
#define LOG(...) do { if (br_log) br_log(__VA_ARGS__); else rt64_log(__VA_ARGS__); } while (0)
#define HMON_PRIMARY ((HMONITOR)(uintptr_t)0x00010001)   /* user32.c: the one monitor */

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
/* dxvk-native's headers only declare IID_IUnknown (DEFINE_GUID without INITGUID). */
static const GUID BR_IID_IUnknown = {0x00000000, 0x0000, 0x0000, {0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};

/* ------------------------------------------------------------ wrapper pool */
#define BR_MAGIC 0x52445733u     /* "3WDR" */
typedef struct BrWrap {
    uint64_t vtbl;               /* guest-visible: the game reads this */
    void *host;                  /* dxvk interface pointer */
    void *ident;                 /* the object's IUnknown pointer (shared by its wrappers) */
    struct BrWrap *sib;          /* ring of wrappers with the same ident */
    int32_t iface;
    uint32_t magic;
} BrWrap;
#define POOL_BYTES (64u << 20)   /* 2M wrappers; mmap'd lazily */
static uint8_t *g_pool;
static size_t g_pool_used;
static BrWrap *g_free;

static int is_wrap(const void *p) {
    const uint8_t *b = p;
    return g_pool && b >= g_pool && b < g_pool + g_pool_used && ((size_t)(b - g_pool) % sizeof(BrWrap)) == 0
           && ((const BrWrap *)p)->magic == BR_MAGIC;
}
static BrWrap *wrap_alloc(void) {
    if (!g_pool) { g_pool = rt64_mmap(POOL_BYTES); if (!g_pool) { LOG("d3d11: wrapper pool mmap failed"); abort(); } }
    BrWrap *w;
    if (g_free) { w = g_free; g_free = (BrWrap *)w->host; }
    else {
        if (g_pool_used + sizeof(BrWrap) > POOL_BYTES) { LOG("d3d11: wrapper pool exhausted"); abort(); }
        w = (BrWrap *)(g_pool + g_pool_used); g_pool_used += sizeof(BrWrap);
    }
    memset(w, 0, sizeof *w);
    return w;
}

/* ------------------------------------------- pointer -> pointer hash maps */
typedef struct { void *k; void *v; } Ent;
typedef struct { Ent *e; size_t cap, n; } Map;
#define TOMB ((void *)1)
static size_t hp(const void *p) { uint64_t x = (uint64_t)(uintptr_t)p; x ^= x >> 33; x *= 0xff51afd7ed558ccdull; x ^= x >> 33; return (size_t)x; }
static void map_put(Map *m, void *k, void *v);
static void map_grow(Map *m) {
    Map o = *m; m->cap = o.cap ? o.cap * 2 : 1024; m->n = 0; m->e = calloc(m->cap, sizeof(Ent));
    for (size_t i = 0; i < o.cap; i++) if (o.e[i].k && o.e[i].k != TOMB) map_put(m, o.e[i].k, o.e[i].v);
    free(o.e);
}
static void map_put(Map *m, void *k, void *v) {
    if ((m->n + 1) * 4 >= m->cap * 3) map_grow(m);
    size_t i = hp(k) & (m->cap - 1);
    while (m->e[i].k && m->e[i].k != TOMB && m->e[i].k != k) i = (i + 1) & (m->cap - 1);
    if (m->e[i].k != k) m->n++;
    m->e[i].k = k; m->e[i].v = v;
}
static void *map_get(const Map *m, const void *k) {
    if (!m->cap) return NULL;
    size_t i = hp(k) & (m->cap - 1);
    while (m->e[i].k) { if (m->e[i].k == k) return m->e[i].v; i = (i + 1) & (m->cap - 1); }
    return NULL;
}
static void map_del(Map *m, const void *k) {
    if (!m->cap) return;
    size_t i = hp(k) & (m->cap - 1);
    while (m->e[i].k) { if (m->e[i].k == k) { m->e[i].k = TOMB; m->e[i].v = NULL; return; } i = (i + 1) & (m->cap - 1); }
}
static Map g_by_host;     /* dxvk interface pointer -> BrWrap */
static Map g_by_ident;    /* IUnknown pointer -> one BrWrap of the ring */
static Map g_class;       /* dxvk host vtable pointer -> (iface index + 2) chosen for it */
static Map g_hwnd;        /* SDL_Window -> guest HWND */
static Map g_proxy;       /* guest object -> host proxy */

/* ------------------------------------------------------------- vtables */
static uint64_t *g_vt[256];
static const uint64_t *vtable_of(int k) {
    if (!g_vt[k]) {
        int n = br_ifaces[k].nslots;
        uint64_t *v = rt64_mmap((size_t)n * 8);
        for (int s = 0; s < n; s++) v[s] = rt64_thunk_of("d3d11_vt", br_slots[k][s]);
        g_vt[k] = v;
    }
    return g_vt[k];
}
static int is_desc(int k, int anc) {               /* k == anc or derives from it */
    for (; k >= 0; k = br_ifaces[k].parent) if (k == anc) return 1;
    return anc < 0;                                 /* every interface derives from IUnknown */
}
static int iface_of_iid(REFIID riid) {
    if (!riid) return -2;
    if (!memcmp(riid, &BR_IID_IUnknown, sizeof(GUID))) return -1;
    for (int k = 0; k < br_niface; k++) if (!memcmp(riid, br_ifaces[k].iid, sizeof(GUID))) return k;
    return -2;
}

/* The deepest interface (most vtable slots) the dxvk object answers on this
 * same pointer, among those derived from `declared`. Cached per dxvk class. */
static int pick_iface(IUnknown *h, int declared) {
    void *cls = *(void **)h;
    void *c = map_get(&g_class, cls);
    if (c) { int k = (int)(intptr_t)c - 2; if (is_desc(k, declared)) return k; }
    int best = declared >= 0 ? declared : -1, bestn = declared >= 0 ? br_ifaces[declared].nslots : 0;
    for (int k = 0; k < br_niface; k++) {
        if (k == declared || !is_desc(k, declared) || br_ifaces[k].nslots <= bestn) continue;
        void *p = NULL;
        if (h->lpVtbl->QueryInterface(h, br_ifaces[k].iid, &p) >= 0 && p) {
            IUnknown *u = p; u->lpVtbl->Release(u);
            if (p == (void *)h) { best = k; bestn = br_ifaces[k].nslots; }
        }
    }
    if (best < 0) { LOG("d3d11: no known interface for object %p (class %p)", (void *)h, cls); best = 0; }
    map_put(&g_class, cls, (void *)(intptr_t)(best + 2));
    return best;
}

void *br_wrap(void *host, int iface) {
    if (!host) return NULL;
    pthread_mutex_lock(&g_lock);
    BrWrap *w = map_get(&g_by_host, host);
    if (!w) {
        IUnknown *h = host;
        int k = pick_iface(h, iface);
        void *ident = NULL;
        if (h->lpVtbl->QueryInterface(h, &BR_IID_IUnknown, &ident) >= 0 && ident) ((IUnknown *)ident)->lpVtbl->Release(ident);
        else ident = host;
        w = wrap_alloc();
        w->vtbl = (uint64_t)(uintptr_t)vtable_of(k);
        w->host = host; w->ident = ident; w->iface = k; w->magic = BR_MAGIC;
        BrWrap *ring = map_get(&g_by_ident, ident);
        if (ring) { w->sib = ring->sib; ring->sib = w; } else { w->sib = w; map_put(&g_by_ident, ident, w); }
        map_put(&g_by_host, host, w);
    }
    pthread_mutex_unlock(&g_lock);
    return w;
}
void br_wrap_arr(void **arr, UINT n, int iface) {
    if (!arr || n > BR_MAX_ARR) return;
    for (UINT i = 0; i < n; i++) arr[i] = br_wrap(arr[i], iface);
}
void *br_wrap_iid(void *host, REFIID riid) {
    if (!host) return NULL;
    int k = iface_of_iid(riid);
    if (k == -2) {
        const GUID *g = riid;
        LOG("d3d11: object returned for an interface the bridge has no vtable for ({%08x-%04x-%04x-...}): released",
            g->Data1, g->Data2, g->Data3);
        ((IUnknown *)host)->lpVtbl->Release(host);
        return NULL;
    }
    return br_wrap(host, k);
}
/* Release reached 0: every wrapper of the object goes. */
static void forget(BrWrap *w) {
    pthread_mutex_lock(&g_lock);
    if (w->magic == BR_MAGIC) {
        void *ident = w->ident;
        BrWrap *x = w;
        do {
            BrWrap *nx = x->sib;
            map_del(&g_by_host, x->host);
            x->magic = 0; x->vtbl = 0; x->host = g_free; g_free = x;
            x = nx;
        } while (x && x != w);
        map_del(&g_by_ident, ident);
    }
    pthread_mutex_unlock(&g_lock);
}

/* ---- guest objects handed to dxvk (SetPrivateDataInterface): a host-ABI proxy ---- */
typedef struct BrProxy { const IUnknownVtbl *lpVtbl; uint64_t guest; uint32_t magic; } BrProxy;
#define PROXY_MAGIC 0x50525858u
static void guest_thread(void) {
    if (rt64_thread_current()) return;
    if (k32_self) k32_self();
    if (&k32_thread_attach && k32_thread_attach) k32_thread_attach(256 * 1024);
}
static uint64_t guest_method(uint64_t obj, int slot) {
    guest_thread();
    uint64_t vt = *(uint64_t *)(uintptr_t)obj;
    uint64_t fn = ((uint64_t *)(uintptr_t)vt)[slot];
    return rt64_call_guest(fn, 1, &obj);
}
static HRESULT STDMETHODCALLTYPE px_qi(IUnknown *t, REFIID riid, void **pp) {
    if (!pp) return E_POINTER;
    if (!memcmp(riid, &BR_IID_IUnknown, sizeof(GUID))) { t->lpVtbl->AddRef(t); *pp = t; return S_OK; }
    *pp = NULL; return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE px_addref(IUnknown *t) { return (ULONG)guest_method(((BrProxy *)t)->guest, 1); }
static ULONG STDMETHODCALLTYPE px_release(IUnknown *t) { return (ULONG)guest_method(((BrProxy *)t)->guest, 2); }
static const IUnknownVtbl g_proxy_vt = { px_qi, px_addref, px_release };
static void *proxy_of(uint64_t guest) {
    pthread_mutex_lock(&g_lock);
    BrProxy *p = map_get(&g_proxy, (void *)(uintptr_t)guest);
    if (!p) {                                   /* kept for the process lifetime (few, small) */
        p = calloc(1, sizeof *p); p->lpVtbl = &g_proxy_vt; p->guest = guest; p->magic = PROXY_MAGIC;
        map_put(&g_proxy, (void *)(uintptr_t)guest, p);
        map_put(&g_proxy, p, p);                /* also findable by its own address */
    }
    pthread_mutex_unlock(&g_lock);
    return p;
}

/* ------------------------------------------------------------- unwrapping */
void *br_unwrap_this(CPU *c) {
    BrWrap *w = (BrWrap *)(uintptr_t)c->r[1];
    if (!is_wrap(w)) {
        LOG("d3d11: method called on %p, which is not a bridge object (return address %#llx)", (void *)w,
            (unsigned long long)*(uint64_t *)(uintptr_t)c->r[4]);
        abort();
    }
    return w->host;
}
void *br_unwrap(uint64_t g) {
    if (!g) return NULL;
    void *p = (void *)(uintptr_t)g;
    if (is_wrap(p)) return ((BrWrap *)p)->host;
    static int once;
    if (!once) { once = 1; LOG("d3d11: a non-bridge object %p was passed where a D3D11/DXGI object was expected", p); }
    return p;
}
void *const *br_unwrap_arr(void **tmp, void *const *g, UINT n) {
    if (!g || n > BR_MAX_ARR) return NULL;            /* KEEP_* sentinels: the pointer is ignored */
    for (UINT i = 0; i < n; i++) tmp[i] = br_unwrap((uint64_t)(uintptr_t)g[i]);
    return tmp;
}
void br_fix_private_data(UINT *size, void *data) {
    if (!size || *size != 8 || !data) return;
    void *p; memcpy(&p, data, 8);
    pthread_mutex_lock(&g_lock);
    BrProxy *px = map_get(&g_proxy, p);
    BrWrap *w = px ? NULL : map_get(&g_by_host, p);
    pthread_mutex_unlock(&g_lock);
    if (px && px == p) { uint64_t g = px->guest; memcpy(data, &g, 8); }
    else if (w) { memcpy(data, &w, 8); }
}

/* --------------------------------------------------------- HWND, strings */
HWND br_hwnd_in(HWND guest) {
    if (!guest) return NULL;
    void *sdl = u32_backend_window(guest);
    if (!sdl) { LOG("d3d11: HWND %p has no window", guest); return NULL; }
    pthread_mutex_lock(&g_lock); map_put(&g_hwnd, sdl, guest); pthread_mutex_unlock(&g_lock);
    return (HWND)sdl;
}
HWND br_hwnd_out(HWND host) {
    if (!host) return NULL;
    pthread_mutex_lock(&g_lock); HWND g = map_get(&g_hwnd, host); pthread_mutex_unlock(&g_lock);
    return g;
}
LPCWSTR br_wstr(wchar_t *buf, int n, uint64_t g) {
    if (!g) return NULL;
    const uint16_t *s = (const uint16_t *)(uintptr_t)g;
    int i = 0;
    for (; s[i] && i < n - 1; i++) buf[i] = s[i];
    buf[i] = 0;
    return buf;
}
static void w32_to_w16(uint16_t *d, const wchar_t *s, int n) {
    int i = 0;
    for (; s[i] && i < n - 1; i++) d[i] = s[i] < 0x10000 ? (uint16_t)s[i] : '?';
    for (; i < n; i++) d[i] = 0;
}

/* ================================================= hand-written methods */
#define SELF(T) T *self = (T *)br_unwrap_this(c)
#define RET(x) (c->r[0] = (uint64_t)(int64_t)(x))

/* ---- IUnknown ---- */
void br_IUnknown_QueryInterface(CPU *c) {
    SELF(IUnknown);
    REFIID riid = (REFIID)(uintptr_t)br_arg(c, 1);
    void **pp = (void **)(uintptr_t)br_arg(c, 2);
    if (!pp) { RET(E_POINTER); return; }
    int k = iface_of_iid(riid);
    void *h = NULL;
    HRESULT r = self->lpVtbl->QueryInterface(self, riid, &h);
    if (r >= 0 && h && k == -2) {
        static int n;
        if (n++ < 20) LOG("d3d11: QueryInterface({%08x-...}) answered by dxvk but has no bridge vtable: E_NOINTERFACE",
                          riid->Data1);
        ((IUnknown *)h)->lpVtbl->Release(h);
        *pp = NULL; RET(E_NOINTERFACE); return;
    }
    *pp = r >= 0 ? br_wrap(h, k) : NULL;
    RET(r);
}
void br_IUnknown_AddRef(CPU *c) { SELF(IUnknown); RET(self->lpVtbl->AddRef(self)); }
void br_IUnknown_Release(CPU *c) {
    BrWrap *w = (BrWrap *)(uintptr_t)c->r[1];
    SELF(IUnknown);
    ULONG r = self->lpVtbl->Release(self);
    if (r == 0) forget(w);
    RET(r);
}

/* ---- private data holding a game object ---- */
static void *iface_arg(uint64_t g) {
    if (!g) return NULL;
    void *p = (void *)(uintptr_t)g;
    return is_wrap(p) ? ((BrWrap *)p)->host : proxy_of(g);
}
void br_ID3D11DeviceChild_SetPrivateDataInterface(CPU *c) {
    SELF(ID3D11DeviceChild);
    RET(self->lpVtbl->SetPrivateDataInterface(self, (REFGUID)(uintptr_t)br_arg(c, 1), iface_arg(br_arg(c, 2))));
}
void br_IDXGIObject_SetPrivateDataInterface(CPU *c) {
    SELF(IDXGIObject);
    RET(self->lpVtbl->SetPrivateDataInterface(self, (REFGUID)(uintptr_t)br_arg(c, 1), iface_arg(br_arg(c, 2))));
}

/* ---- DXGI descriptions with WCHAR strings: Windows layout (WCHAR = 2 bytes) ---- */
#pragma pack(push, 8)
typedef struct { uint16_t Description[128]; UINT VendorId, DeviceId, SubSysId, Revision;
                 SIZE_T DedicatedVideoMemory, DedicatedSystemMemory, SharedSystemMemory; LUID AdapterLuid;
                 UINT Flags; UINT GraphicsPreemptionGranularity, ComputePreemptionGranularity; } GAdapterDesc;
typedef struct { uint16_t DeviceName[32]; RECT DesktopCoordinates; BOOL AttachedToDesktop; DXGI_MODE_ROTATION Rotation;
                 HMONITOR Monitor; UINT BitsPerColor; DXGI_COLOR_SPACE_TYPE ColorSpace; FLOAT RedPrimary[2], GreenPrimary[2],
                 BluePrimary[2], WhitePoint[2], MinLuminance, MaxLuminance, MaxFullFrameLuminance; } GOutputDesc1;
#pragma pack(pop)
_Static_assert(offsetof(GAdapterDesc, DedicatedVideoMemory) == 272 && offsetof(GAdapterDesc, AdapterLuid) == 296
               && offsetof(GAdapterDesc, Flags) == 304 && sizeof(GAdapterDesc) == 320, "DXGI_ADAPTER_DESC3 layout (Windows x64)");
_Static_assert(offsetof(GOutputDesc1, Monitor) == 88 && offsetof(GOutputDesc1, BitsPerColor) == 96 && sizeof(GOutputDesc1) == 152,
               "DXGI_OUTPUT_DESC1 layout (Windows x64)");
static const size_t ADAPTER_SIZE[4] = { 304, 312, 320, 320 };   /* DESC, DESC1, DESC2, DESC3 */

uint64_t rt64_gpu_report_cap(void) __attribute__((weak));
static void adapter_desc(CPU *c, int level) {
    SELF(IDXGIAdapter4);
    void *out = (void *)(uintptr_t)br_arg(c, 1);
    if (!out) { RET(E_INVALIDARG); return; }
    DXGI_ADAPTER_DESC3 h; memset(&h, 0, sizeof h);
    HRESULT r;
    switch (level) {
    case 0: { DXGI_ADAPTER_DESC d; r = self->lpVtbl->GetDesc(self, &d);
              memcpy(h.Description, d.Description, sizeof d.Description); h.VendorId = d.VendorId; h.DeviceId = d.DeviceId;
              h.SubSysId = d.SubSysId; h.Revision = d.Revision; h.DedicatedVideoMemory = d.DedicatedVideoMemory;
              h.DedicatedSystemMemory = d.DedicatedSystemMemory; h.SharedSystemMemory = d.SharedSystemMemory; h.AdapterLuid = d.AdapterLuid; break; }
    case 1: { DXGI_ADAPTER_DESC1 d; r = self->lpVtbl->GetDesc1(self, &d);
              memcpy(h.Description, d.Description, sizeof d.Description); h.VendorId = d.VendorId; h.DeviceId = d.DeviceId;
              h.SubSysId = d.SubSysId; h.Revision = d.Revision; h.DedicatedVideoMemory = d.DedicatedVideoMemory;
              h.DedicatedSystemMemory = d.DedicatedSystemMemory; h.SharedSystemMemory = d.SharedSystemMemory;
              h.AdapterLuid = d.AdapterLuid; h.Flags = d.Flags; break; }
    case 2: { DXGI_ADAPTER_DESC2 d; r = self->lpVtbl->GetDesc2(self, &d);
              memcpy(h.Description, d.Description, sizeof d.Description); h.VendorId = d.VendorId; h.DeviceId = d.DeviceId;
              h.SubSysId = d.SubSysId; h.Revision = d.Revision; h.DedicatedVideoMemory = d.DedicatedVideoMemory;
              h.DedicatedSystemMemory = d.DedicatedSystemMemory; h.SharedSystemMemory = d.SharedSystemMemory;
              h.AdapterLuid = d.AdapterLuid; h.Flags = d.Flags;
              h.GraphicsPreemptionGranularity = d.GraphicsPreemptionGranularity; h.ComputePreemptionGranularity = d.ComputePreemptionGranularity; break; }
    default: r = self->lpVtbl->GetDesc3(self, &h); break;
    }
    if (r >= 0) {
        uint64_t cap = rt64_gpu_report_cap ? rt64_gpu_report_cap() : 0;
        if (cap && h.DedicatedVideoMemory > cap) h.DedicatedVideoMemory = cap;
        /* 0.1.140: shared system memory (DXVK: from the phone's real RAM) at most half the planned RAM */
        { uint64_t rt64_ram_plan(void) __attribute__((weak)); uint64_t plan = rt64_ram_plan ? rt64_ram_plan() / 2 : 0;
          if (plan && h.SharedSystemMemory > plan) h.SharedSystemMemory = plan;
          if (plan && h.DedicatedSystemMemory > plan) h.DedicatedSystemMemory = plan; }
        GAdapterDesc g; memset(&g, 0, sizeof g);
        w32_to_w16(g.Description, h.Description, 128);
        g.VendorId = h.VendorId; g.DeviceId = h.DeviceId; g.SubSysId = h.SubSysId; g.Revision = h.Revision;
        g.DedicatedVideoMemory = h.DedicatedVideoMemory; g.DedicatedSystemMemory = h.DedicatedSystemMemory;
        g.SharedSystemMemory = h.SharedSystemMemory; g.AdapterLuid = h.AdapterLuid; g.Flags = (UINT)h.Flags;
        g.GraphicsPreemptionGranularity = h.GraphicsPreemptionGranularity; g.ComputePreemptionGranularity = h.ComputePreemptionGranularity;
        memcpy(out, &g, ADAPTER_SIZE[level]);
    }
    RET(r);
}
/* The LOCAL segment the game plans its streaming with ("VMEM Budget", and "Video Usage" in its
 * [Render] line). The DXGI here is DXVK's, which only counts its own D3D11 memory: the game's D3D12
 * memory (vkd3d-proton) showed as "Video Usage: 0MB", so its texture streaming never saw memory
 * running out and never demoted anything. The GPU shares the phone's RAM, and on a 3.6 GB phone the
 * game was killed for low memory with ~1.8 GB of GPU memory in use in the world (0.1.38). So:
 * usage = live Vulkan memory under vkd3d-proton (d3d12_bridge.c), budget = rt64_gpu_usage_budget(). */
uint64_t br12_mem_total(void) __attribute__((weak));
uint64_t br12_vk_live(void) __attribute__((weak));
uint64_t rt64_gpu_usage_budget(void) __attribute__((weak));
void br_IDXGIAdapter3_QueryVideoMemoryInfo(CPU *c) {
    SELF(IDXGIAdapter3);
    UINT node = (UINT)br_arg(c, 1);
    DXGI_MEMORY_SEGMENT_GROUP group = (DXGI_MEMORY_SEGMENT_GROUP)br_arg(c, 2);
    DXGI_QUERY_VIDEO_MEMORY_INFO *info = (DXGI_QUERY_VIDEO_MEMORY_INFO *)(uintptr_t)br_arg(c, 3);
    HRESULT r = self->lpVtbl->QueryVideoMemoryInfo(self, node, group, info);
    uint64_t budget = rt64_gpu_usage_budget ? rt64_gpu_usage_budget() : 0;
    if (r >= 0 && info && budget && group == DXGI_MEMORY_SEGMENT_GROUP_LOCAL) {
        /* live Vulkan memory: it goes down again when the game frees (the D3D12 "created" count does not) */
        uint64_t used = br12_vk_live ? br12_vk_live() : 0;
        if (!used && br12_mem_total) used = br12_mem_total();
        uint64_t real = used;
        /* 0.1.81: the game reads CurrentUsage as "Video Usage" and its streamer holds back whenever it is over
         * Budget. It cannot see that its textures are stored at 4x4 (thousands of them, ~1 GB at their own size),
         * so it was over 1300 MB the whole time (log 1d448b76: 1528-1670 MB) and models stayed cubes. Below a
         * safety line it is now shown just under its budget (no extra headroom, so it does not grow its pools);
         * from that line on the real figure again, so it cuts back before the driver's 2048 MB limit.
         * RT64_GPU_SAFE_MB sets the line (default 1800), 0 = always the real figure. */
        static uint64_t safe = UINT64_MAX;
        if (safe == UINT64_MAX) { const char *e = getenv("RT64_GPU_SAFE_MB"); safe = (e ? strtoull(e, NULL, 10) : 1800) << 20; }
        if (safe && real < safe && used + (96ull << 20) > budget) used = budget - (96ull << 20);
        info->Budget = budget;
        info->CurrentUsage = used;
        info->CurrentReservation = 0;
        info->AvailableForReservation = budget / 2;
        static int said; static uint64_t over;
        if (!said++) rt64_log("budgets: GPU memory the game plans with: budget %llu MB, in use %llu MB",
                              (unsigned long long)(budget >> 20), (unsigned long long)(used >> 20));
        if (used > budget && !over) { over = 1; rt64_log("budgets: game's GPU memory (%llu MB) is over its budget; it should now lower texture detail",
                                                           (unsigned long long)(used >> 20)); }
        { static int shown; if (real != used && shown < 3 && (real >> 26) != 0) { static uint64_t last; if ((real >> 26) != (last >> 26)) { last = real; shown++;
              rt64_log("budgets: GPU memory %llu MB, shown to the game as %llu MB (under its %llu MB budget until %llu MB)",
                       (unsigned long long)(real >> 20), (unsigned long long)(used >> 20), (unsigned long long)(budget >> 20), (unsigned long long)(safe >> 20)); } } }
        if (used + (64ull << 20) < budget) over = 0;
    }
    RET(r);
}
void br_IDXGIAdapter_GetDesc(CPU *c)   { adapter_desc(c, 0); }
void br_IDXGIAdapter1_GetDesc1(CPU *c) { adapter_desc(c, 1); }
void br_IDXGIAdapter2_GetDesc2(CPU *c) { adapter_desc(c, 2); }
void br_IDXGIAdapter4_GetDesc3(CPU *c) { adapter_desc(c, 3); }

void u32_screen_size(int *w, int *h);   /* user32.c: the render size the game is shown as its desktop */
/* Outputs: the one SDL display, SDR (sRGB / Rec.709), user32's monitor handle. */
static void output_desc(CPU *c, int one) {
    SELF(IDXGIOutput6);
    void *out = (void *)(uintptr_t)br_arg(c, 1);
    if (!out) { RET(E_INVALIDARG); return; }
    DXGI_OUTPUT_DESC1 h; memset(&h, 0, sizeof h);
    HRESULT r;
    if (one) r = self->lpVtbl->GetDesc1(self, &h);
    else { DXGI_OUTPUT_DESC d; r = self->lpVtbl->GetDesc(self, &d);
           memcpy(h.DeviceName, d.DeviceName, sizeof d.DeviceName); h.DesktopCoordinates = d.DesktopCoordinates;
           h.AttachedToDesktop = d.AttachedToDesktop; h.Rotation = d.Rotation; }
    if (r >= 0) {
        GOutputDesc1 g; memset(&g, 0, sizeof g);
        w32_to_w16(g.DeviceName, h.DeviceName, 32);
        /* The desktop is the render size, as user32 reports it (GetMonitorInfo, GetSystemMetrics,
         * EnumDisplaySettings, the display-mode list). dxvk's output gives the phone's real panel
         * (1920x1080): the game then laid its 384x216 picture out for a 1920-wide desktop and
         * showed it small in the top-left corner (0.1.23). */
        { int sw, sh; u32_screen_size(&sw, &sh);
          if (sw > 0 && sh > 0) { h.DesktopCoordinates.left = 0; h.DesktopCoordinates.top = 0;
                                  h.DesktopCoordinates.right = sw; h.DesktopCoordinates.bottom = sh; } }
        g.DesktopCoordinates = h.DesktopCoordinates; g.AttachedToDesktop = TRUE; g.Rotation = h.Rotation;
        g.Monitor = HMON_PRIMARY;
        g.BitsPerColor = 8; g.ColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
        g.RedPrimary[0] = 0.64f; g.RedPrimary[1] = 0.33f; g.GreenPrimary[0] = 0.30f; g.GreenPrimary[1] = 0.60f;
        g.BluePrimary[0] = 0.15f; g.BluePrimary[1] = 0.06f; g.WhitePoint[0] = 0.3127f; g.WhitePoint[1] = 0.3290f;
        g.MinLuminance = 0.5f; g.MaxLuminance = 270.0f; g.MaxFullFrameLuminance = 270.0f;
        memcpy(out, &g, one ? sizeof g : 96);
    }
    RET(r);
}
void br_IDXGIOutput_GetDesc(CPU *c)   { output_desc(c, 0); }
void br_IDXGIOutput6_GetDesc1(CPU *c) { output_desc(c, 1); }
void br_IDXGIOutput_TakeOwnership(CPU *c) { (void)br_unwrap_this(c); RET(DXGI_ERROR_UNSUPPORTED); }   /* no exclusive fullscreen */
void br_IDXGIOutput_SetGammaControl(CPU *c) { (void)br_unwrap_this(c); RET(S_OK); }                 /* fullscreen-only on Windows */

/* ---- swap chains ---- */
/* A swapchain on a D3D12 queue: vkd3d-proton's own (d3d12_bridge.c). */
int br12_is_object(void *obj);
long d3d12br_create_swapchain(void *queue, void *sdl_window, void *guest_hwnd, const void *desc1, void *guest_factory, void **out);
static int d3d12_swapchain(CPU *c, uint64_t queue, HWND guest_hwnd, const DXGI_SWAP_CHAIN_DESC1 *d1, void **pp) {
    if (!queue || !br12_is_object((void *)(uintptr_t)queue)) return 0;
    void *win = guest_hwnd ? u32_backend_window(guest_hwnd) : NULL;
    if (!win) { LOG("d3d12: swapchain window %p has no SDL window", guest_hwnd); RET(DXGI_ERROR_INVALID_CALL); return 1; }
    void *out = NULL;
    HRESULT r = d3d12br_create_swapchain((void *)(uintptr_t)queue, win, guest_hwnd, d1, (void *)(uintptr_t)c->r[1], &out);
    if (pp) *pp = r >= 0 ? out : NULL;
    RET(r);
    return 1;
}

void br_IDXGIFactory_CreateSwapChain(CPU *c) {
    {   const DXGI_SWAP_CHAIN_DESC *g0 = (const DXGI_SWAP_CHAIN_DESC *)(uintptr_t)br_arg(c, 2);
        if (g0) {
            DXGI_SWAP_CHAIN_DESC1 d1; memset(&d1, 0, sizeof d1);
            d1.Width = g0->BufferDesc.Width; d1.Height = g0->BufferDesc.Height; d1.Format = g0->BufferDesc.Format;
            d1.SampleDesc = g0->SampleDesc; d1.BufferUsage = g0->BufferUsage; d1.BufferCount = g0->BufferCount;
            d1.SwapEffect = g0->SwapEffect; d1.Flags = g0->Flags;
            if (d3d12_swapchain(c, br_arg(c, 1), g0->OutputWindow, &d1, (void **)(uintptr_t)br_arg(c, 3))) return;
        } }
    SELF(IDXGIFactory);
    IUnknown *dev = br_unwrap(br_arg(c, 1));
    const DXGI_SWAP_CHAIN_DESC *gd = (const DXGI_SWAP_CHAIN_DESC *)(uintptr_t)br_arg(c, 2);
    IDXGISwapChain **pp = (IDXGISwapChain **)(uintptr_t)br_arg(c, 3);
    if (!gd || !pp) { RET(DXGI_ERROR_INVALID_CALL); return; }
    DXGI_SWAP_CHAIN_DESC d = *gd;
    d.OutputWindow = br_hwnd_in(gd->OutputWindow);
    d.Windowed = TRUE;
    IDXGISwapChain *h = NULL;
    HRESULT r = self->lpVtbl->CreateSwapChain(self, dev, &d, &h);
    LOG("d3d11: CreateSwapChain %ux%u format %d, %u buffers, effect %d -> %#x", d.BufferDesc.Width, d.BufferDesc.Height,
        d.BufferDesc.Format, d.BufferCount, d.SwapEffect, (unsigned)r);
    *pp = r >= 0 ? br_wrap(h, BRI_IDXGISwapChain) : NULL;
    RET(r);
}
void br_IDXGIFactory2_CreateSwapChainForHwnd(CPU *c) {
    if (br_arg(c, 3) && d3d12_swapchain(c, br_arg(c, 1), (HWND)(uintptr_t)br_arg(c, 2),
            (const DXGI_SWAP_CHAIN_DESC1 *)(uintptr_t)br_arg(c, 3), (void **)(uintptr_t)br_arg(c, 6))) return;
    SELF(IDXGIFactory2);
    IUnknown *dev = br_unwrap(br_arg(c, 1));
    HWND hw = br_hwnd_in((HWND)(uintptr_t)br_arg(c, 2));
    const DXGI_SWAP_CHAIN_DESC1 *desc = (const DXGI_SWAP_CHAIN_DESC1 *)(uintptr_t)br_arg(c, 3);
    IDXGIOutput *restrict_to = br_unwrap(br_arg(c, 5));
    IDXGISwapChain1 **pp = (IDXGISwapChain1 **)(uintptr_t)br_arg(c, 6);
    if (!pp) { RET(DXGI_ERROR_INVALID_CALL); return; }
    IDXGISwapChain1 *h = NULL;
    if (!dev) { void rt64_log_guest_stack(const char *why); rt64_log_guest_stack("CreateSwapChainForHwnd with no device"); }
    HRESULT r = self->lpVtbl->CreateSwapChainForHwnd(self, dev, hw, desc, NULL /* windowed: no fullscreen desc */, restrict_to, &h);
    if (desc) LOG("d3d11: CreateSwapChainForHwnd %ux%u format %d, %u buffers, effect %d, usage %#x, flags %#x, scaling %d, alpha %d (device %p, window %p) -> %#x",
                  desc->Width, desc->Height, desc->Format, desc->BufferCount, desc->SwapEffect, (unsigned)desc->BufferUsage,
                  (unsigned)desc->Flags, desc->Scaling, desc->AlphaMode, (void *)dev, (void *)hw, (unsigned)r);
    *pp = r >= 0 ? br_wrap(h, BRI_IDXGISwapChain1) : NULL;
    RET(r);
}
void br_IDXGIFactory2_CreateSwapChainForCoreWindow(CPU *c) {
    (void)br_unwrap_this(c); void **pp = (void **)(uintptr_t)br_arg(c, 4); if (pp) *pp = NULL; RET(DXGI_ERROR_UNSUPPORTED);
}
void br_IDXGIFactory2_CreateSwapChainForComposition(CPU *c) {
    (void)br_unwrap_this(c); void **pp = (void **)(uintptr_t)br_arg(c, 3); if (pp) *pp = NULL; RET(DXGI_ERROR_UNSUPPORTED);
}
void br_IDXGISwapChain_GetDesc(CPU *c) {
    SELF(IDXGISwapChain);
    DXGI_SWAP_CHAIN_DESC *d = (DXGI_SWAP_CHAIN_DESC *)(uintptr_t)br_arg(c, 1);
    HRESULT r = self->lpVtbl->GetDesc(self, d);
    if (r >= 0 && d) d->OutputWindow = br_hwnd_out(d->OutputWindow);
    RET(r);
}
/* No exclusive fullscreen on a phone: the window is already the whole screen.
 * The state the game set is remembered so GetFullscreenState agrees with it. */
static Map g_fs;
void br_IDXGISwapChain_SetFullscreenState(CPU *c) {
    (void)br_unwrap_this(c);
    BOOL fs = (BOOL)br_arg(c, 1);
    pthread_mutex_lock(&g_lock); map_put(&g_fs, (void *)(uintptr_t)c->r[1], (void *)(intptr_t)(fs ? 2 : 1)); pthread_mutex_unlock(&g_lock);
    RET(S_OK);
}
void br_IDXGISwapChain_GetFullscreenState(CPU *c) {
    (void)br_unwrap_this(c);
    BOOL *fs = (BOOL *)(uintptr_t)br_arg(c, 1);
    IDXGIOutput **out = (IDXGIOutput **)(uintptr_t)br_arg(c, 2);
    pthread_mutex_lock(&g_lock); intptr_t v = (intptr_t)map_get(&g_fs, (void *)(uintptr_t)c->r[1]); pthread_mutex_unlock(&g_lock);
    if (fs) *fs = v == 2;
    if (out) *out = NULL;
    RET(S_OK);
}
/* SDR only: sRGB / Rec.709. */
void br_IDXGISwapChain3_CheckColorSpaceSupport(CPU *c) {
    (void)br_unwrap_this(c);
    DXGI_COLOR_SPACE_TYPE cs = (DXGI_COLOR_SPACE_TYPE)br_arg(c, 1);
    UINT *sup = (UINT *)(uintptr_t)br_arg(c, 2);
    if (!sup) { RET(E_INVALIDARG); return; }
    *sup = cs == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 ? DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT : 0;
    RET(S_OK);
}
void br_IDXGISwapChain3_SetColorSpace1(CPU *c) {
    (void)br_unwrap_this(c);
    RET((DXGI_COLOR_SPACE_TYPE)br_arg(c, 1) == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 ? S_OK : E_INVALIDARG);
}
void br_IDXGISwapChain4_SetHDRMetaData(CPU *c) {
    (void)br_unwrap_this(c);
    RET((DXGI_HDR_METADATA_TYPE)br_arg(c, 1) == DXGI_HDR_METADATA_TYPE_NONE ? S_OK : DXGI_ERROR_UNSUPPORTED);
}

/* ================================================= d3d11.dll / dxgi.dll */
#define D3D11_DEBUG_FLAGS (D3D11_CREATE_DEVICE_DEBUG | D3D11_CREATE_DEVICE_DEBUGGABLE | D3D11_CREATE_DEVICE_PREVENT_ALTERING_LAYER_SETTINGS_FROM_REGISTRY)

static void log_device(HRESULT r, ID3D11Device *d, D3D_FEATURE_LEVEL fl) {
    LOG("d3d11: D3D11CreateDevice -> %#x, device %p, feature level %#x", (unsigned)r, (void *)d, (unsigned)fl);
}
static void x_D3D11CreateDevice(CPU *c) {
    IDXGIAdapter *ad = br_unwrap(br_arg(c, 0));
    D3D_DRIVER_TYPE dt = (D3D_DRIVER_TYPE)br_arg(c, 1);
    UINT flags = (UINT)br_arg(c, 3) & ~D3D11_DEBUG_FLAGS;
    const D3D_FEATURE_LEVEL *fls = (const D3D_FEATURE_LEVEL *)(uintptr_t)br_arg(c, 4);
    UINT nfl = (UINT)br_arg(c, 5), sdk = (UINT)br_arg(c, 6);
    ID3D11Device **pdev = (ID3D11Device **)(uintptr_t)br_arg(c, 7);
    D3D_FEATURE_LEVEL *pfl = (D3D_FEATURE_LEVEL *)(uintptr_t)br_arg(c, 8);
    ID3D11DeviceContext **pctx = (ID3D11DeviceContext **)(uintptr_t)br_arg(c, 9);
    ID3D11Device *dev = NULL; ID3D11DeviceContext *ctx = NULL; D3D_FEATURE_LEVEL fl = 0;
    HRESULT r = D3D11CreateDevice(ad, dt, NULL, flags, fls, nfl, sdk, pdev ? &dev : NULL, &fl, pctx ? &ctx : NULL);
    log_device(r, dev, fl);
    if (pdev) *pdev = br_wrap(dev, BRI_ID3D11Device);
    if (pctx) *pctx = br_wrap(ctx, BRI_ID3D11DeviceContext);
    if (pfl) *pfl = fl;
    RET(r);
}
static void x_D3D11CreateDeviceAndSwapChain(CPU *c) {
    IDXGIAdapter *ad = br_unwrap(br_arg(c, 0));
    D3D_DRIVER_TYPE dt = (D3D_DRIVER_TYPE)br_arg(c, 1);
    UINT flags = (UINT)br_arg(c, 3) & ~D3D11_DEBUG_FLAGS;
    const D3D_FEATURE_LEVEL *fls = (const D3D_FEATURE_LEVEL *)(uintptr_t)br_arg(c, 4);
    UINT nfl = (UINT)br_arg(c, 5), sdk = (UINT)br_arg(c, 6);
    const DXGI_SWAP_CHAIN_DESC *gd = (const DXGI_SWAP_CHAIN_DESC *)(uintptr_t)br_arg(c, 7);
    IDXGISwapChain **psc = (IDXGISwapChain **)(uintptr_t)br_arg(c, 8);
    ID3D11Device **pdev = (ID3D11Device **)(uintptr_t)br_arg(c, 9);
    D3D_FEATURE_LEVEL *pfl = (D3D_FEATURE_LEVEL *)(uintptr_t)br_arg(c, 10);
    ID3D11DeviceContext **pctx = (ID3D11DeviceContext **)(uintptr_t)br_arg(c, 11);
    DXGI_SWAP_CHAIN_DESC d, *dp = NULL;
    if (gd) { d = *gd; d.OutputWindow = br_hwnd_in(gd->OutputWindow); d.Windowed = TRUE; dp = &d; }
    ID3D11Device *dev = NULL; ID3D11DeviceContext *ctx = NULL; IDXGISwapChain *sc = NULL; D3D_FEATURE_LEVEL fl = 0;
    HRESULT r = D3D11CreateDeviceAndSwapChain(ad, dt, NULL, flags, fls, nfl, sdk, dp, psc ? &sc : NULL,
                                              pdev ? &dev : NULL, &fl, pctx ? &ctx : NULL);
    log_device(r, dev, fl);
    if (psc) *psc = br_wrap(sc, BRI_IDXGISwapChain);
    if (pdev) *pdev = br_wrap(dev, BRI_ID3D11Device);
    if (pctx) *pctx = br_wrap(ctx, BRI_ID3D11DeviceContext);
    if (pfl) *pfl = fl;
    RET(r);
}
static void x_D3D11On12CreateDevice(CPU *c) { (void)c; RET(E_NOTIMPL); }
static void factory_out(CPU *c, HRESULT r, void *h, REFIID riid, void **pp) {
    LOG("d3d11: CreateDXGIFactory -> %#x", (unsigned)r);
    if (pp) *pp = r >= 0 ? br_wrap_iid(h, riid) : NULL;
    if (r >= 0 && pp && !*pp) r = E_NOINTERFACE;
    RET(r);
}
void be_vulkan_ready(void);
static void x_CreateDXGIFactory(CPU *c) {
    REFIID riid = (REFIID)(uintptr_t)br_arg(c, 0); void **pp = (void **)(uintptr_t)br_arg(c, 1); void *h = NULL;
    be_vulkan_ready();
    HRESULT r = CreateDXGIFactory(riid, &h);            /* before reading h: argument order is unspecified */
    factory_out(c, r, h, riid, pp);
}
static void x_CreateDXGIFactory1(CPU *c) {
    REFIID riid = (REFIID)(uintptr_t)br_arg(c, 0); void **pp = (void **)(uintptr_t)br_arg(c, 1); void *h = NULL;
    be_vulkan_ready();
    HRESULT r = CreateDXGIFactory1(riid, &h);            /* before reading h: argument order is unspecified */
    factory_out(c, r, h, riid, pp);
}
static void x_CreateDXGIFactory2(CPU *c) {
    UINT flags = (UINT)br_arg(c, 0) & ~1u;           /* DXGI_CREATE_FACTORY_DEBUG */
    REFIID riid = (REFIID)(uintptr_t)br_arg(c, 1); void **pp = (void **)(uintptr_t)br_arg(c, 2); void *h = NULL;
    be_vulkan_ready();
    HRESULT r = CreateDXGIFactory2(flags, riid, &h);            /* before reading h: argument order is unspecified */
    factory_out(c, r, h, riid, pp);
}
static void x_DXGIGetDebugInterface1(CPU *c) {
    void **pp = (void **)(uintptr_t)br_arg(c, 2); if (pp) *pp = NULL; RET(E_NOINTERFACE);
}
static void x_DXGIDeclareAdapterRemovalSupport(CPU *c) { RET(S_OK); }

static const BrShim g_exports[] = {
    { "d3d11.dll", "D3D11CreateDevice", (void (*)(void))x_D3D11CreateDevice },
    { "d3d11.dll", "D3D11CreateDeviceAndSwapChain", (void (*)(void))x_D3D11CreateDeviceAndSwapChain },
    { "d3d11.dll", "D3D11On12CreateDevice", (void (*)(void))x_D3D11On12CreateDevice },
    { "dxgi.dll", "CreateDXGIFactory", (void (*)(void))x_CreateDXGIFactory },
    { "dxgi.dll", "CreateDXGIFactory1", (void (*)(void))x_CreateDXGIFactory1 },
    { "dxgi.dll", "CreateDXGIFactory2", (void (*)(void))x_CreateDXGIFactory2 },
    { "dxgi.dll", "DXGIGetDebugInterface1", (void (*)(void))x_DXGIGetDebugInterface1 },
    { "dxgi.dll", "DXGIDeclareAdapterRemovalSupport", (void (*)(void))x_DXGIDeclareAdapterRemovalSupport },
    { 0, 0, 0 }
};

/* Registered after the stub tables (constructor priority 30 > k32's 20): every
 * method thunk and export takes (CPU *), so float arguments work anywhere. */
__attribute__((constructor(30))) static void br_register(void) {
    rt64_register_shims_ex(br_thunks, BR_PRIO_REAL, BR_FLOAT_ARGS);
    rt64_register_shims_ex(g_exports, BR_PRIO_REAL, BR_FLOAT_ARGS);
}

/* For tests and logs: the interface a wrapper presents (NULL if not a wrapper). */
const char *br_debug_iface(const void *wrap) {
    return is_wrap(wrap) ? br_ifaces[((const BrWrap *)wrap)->iface].name : NULL;
}
