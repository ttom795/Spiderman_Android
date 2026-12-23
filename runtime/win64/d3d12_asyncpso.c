/* 0.1.112: graphics pipelines are built in the background.
 *
 * Why: on the Adreno 610 (Turnip) every new graphics pipeline takes the driver 0.2-1 s to build, and
 * the game asks for them on its render thread the first time it draws something new. In gameplay
 * (log e1e48b99) 100 new pipelines took 18 s of one 20 s stretch: 8 frames, the main thread waiting
 * 15 s of every 20 for the render thread, and streaming barely handing out models.
 *
 * How: CreateGraphicsPipelineState returns at once with a stand-in object (ApsoProxy) that the game
 * holds like any ID3D12PipelineState; worker threads build the real pipeline from a deep copy of the
 * description. Every place the game hands a pipeline back to D3D12 goes through apso_resolve
 * (SetPipelineState, command list Reset/ClearState, CreateCommandList, PipelineLibrary StorePipeline):
 *   - built: the real pipeline is passed on;
 *   - still building: nothing is bound, and the command list's draws are dropped (br12_skip_draw)
 *     until it sets a pipeline that is ready, so the object is missing for a frame or two instead of
 *     the whole game freezing;
 *   - failed to build: same as still building, for good (logged).
 * Calls on the stand-in that need the real object (GetCachedBlob, private data) wait for it.
 * Compute pipelines are still built at once (skipping a dispatch can leave data unwritten).
 * RT64_ASYNC_PSO=0 turns it off; RT64_PSO_THREADS (default 2) sets the number of builders. */
#include "d3d12_br.h"
#include "d3d12_ifaces.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

void w64_log(const char *fmt, ...);
#define LOG w64_log
static const GUID G_IUnknown = {0x00000000, 0x0000, 0x0000, {0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
static const GUID G_Object = {0xc4fec28f, 0x7966, 0x4e95, {0x9f, 0x94, 0xf4, 0x31, 0xcb, 0x56, 0xc3, 0xb8}};
static const GUID G_DeviceChild = {0x905db94b, 0xa00c, 0x4140, {0x9d, 0xf5, 0x2b, 0x64, 0xca, 0x9e, 0xa3, 0x57}};
static const GUID G_Pageable = {0x63ee58fb, 0x1268, 0x4835, {0x86, 0xda, 0xf0, 0x08, 0xce, 0x62, 0xf0, 0xd6}};
static const GUID G_PipelineState = {0x765a30f3, 0xf624, 0x4c6f, {0xa8, 0x28, 0xac, 0xe9, 0x48, 0x62, 0x24, 0x45}};
static int same(const GUID *a, const GUID *b) { return !memcmp(a, b, sizeof *a); }

typedef HRESULT (STDMETHODCALLTYPE *CreateGfxFn)(ID3D12Device *, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *, REFIID, void **);

typedef struct ApsoProxy {
    const ID3D12PipelineStateVtbl *vtbl;
    uint32_t magic;
    _Atomic int refs;
    _Atomic int state;                       /* 0 building, 1 ready, 2 failed */
    _Atomic int orphan;                      /* game released it while it was still building */
    ID3D12PipelineState *_Atomic real;
    ID3D12Device *device;
    CreateGfxFn create;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc;  /* deep copy; pointers into blob */
    void *blob;
    uint64_t queued_ns;
    struct ApsoProxy *next;
} ApsoProxy;
#define APSO_MAGIC 0x4F535041u   /* "APSO" */

static const ID3D12PipelineStateVtbl g_vtbl;
extern int rt64_prefs_seen;   /* k32_file.c */
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;      /* work queued */
static pthread_cond_t g_done = PTHREAD_COND_INITIALIZER;    /* a build finished */
static ApsoProxy *g_head, *g_tail;
static int g_on = -1, g_started;
static _Atomic unsigned g_built, g_failed, g_queued, g_waited, g_skipped_sets, g_dropped, g_timed;
static _Atomic unsigned long long g_build_ns, g_max_ns;

static uint64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }

int br12_apso_on(void) {
    if (g_on < 0) { const char *e = getenv("RT64_ASYNC_PSO"); g_on = !(e && *e == '0');
                    LOG("d3d12: graphics pipelines built %s", g_on ? "in the background (draws wait for them)" : "when asked (RT64_ASYNC_PSO=0)"); }
    return g_on;
}
static inline ApsoProxy *as_proxy(void *p) {
    ApsoProxy *x = p;
    return x && x->vtbl == &g_vtbl && x->magic == APSO_MAGIC ? x : NULL;
}

/* ---------------------------------------------------------------- deep copy of the description */
static size_t al8(size_t n) { return (n + 7) & ~(size_t)7; }
static size_t bc_size(const D3D12_SHADER_BYTECODE *b) { return b->pShaderBytecode ? al8(b->BytecodeLength) : 0; }
static void *put(char **w, const void *src, size_t n) { void *d = *w; if (n) memcpy(d, src, n); *w += al8(n); return d; }
static void bc_copy(char **w, D3D12_SHADER_BYTECODE *b) { if (b->pShaderBytecode) b->pShaderBytecode = put(w, b->pShaderBytecode, b->BytecodeLength); }
/* returns 0 if out of memory */
int apso_copy_desc(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *s, D3D12_GRAPHICS_PIPELINE_STATE_DESC *d, void **blob) {
    *d = *s;
    size_t n = bc_size(&s->VS) + bc_size(&s->PS) + bc_size(&s->DS) + bc_size(&s->HS) + bc_size(&s->GS);
    if (s->InputLayout.pInputElementDescs) {
        n += al8(sizeof(D3D12_INPUT_ELEMENT_DESC) * s->InputLayout.NumElements);
        for (UINT i = 0; i < s->InputLayout.NumElements; i++) if (s->InputLayout.pInputElementDescs[i].SemanticName) n += al8(strlen(s->InputLayout.pInputElementDescs[i].SemanticName) + 1);
    }
    if (s->StreamOutput.pSODeclaration) {
        n += al8(sizeof(D3D12_SO_DECLARATION_ENTRY) * s->StreamOutput.NumEntries);
        for (UINT i = 0; i < s->StreamOutput.NumEntries; i++) if (s->StreamOutput.pSODeclaration[i].SemanticName) n += al8(strlen(s->StreamOutput.pSODeclaration[i].SemanticName) + 1);
    }
    if (s->StreamOutput.pBufferStrides) n += al8(sizeof(UINT) * s->StreamOutput.NumStrides);
    if (s->CachedPSO.pCachedBlob) n += al8(s->CachedPSO.CachedBlobSizeInBytes);
    char *b = malloc(n ? n : 8), *w = b;
    if (!b) return 0;
    bc_copy(&w, &d->VS); bc_copy(&w, &d->PS); bc_copy(&w, &d->DS); bc_copy(&w, &d->HS); bc_copy(&w, &d->GS);
    if (s->InputLayout.pInputElementDescs) {
        D3D12_INPUT_ELEMENT_DESC *e = put(&w, s->InputLayout.pInputElementDescs, sizeof *e * s->InputLayout.NumElements);
        for (UINT i = 0; i < s->InputLayout.NumElements; i++) if (e[i].SemanticName) e[i].SemanticName = put(&w, e[i].SemanticName, strlen(e[i].SemanticName) + 1);
        d->InputLayout.pInputElementDescs = e;
    }
    if (s->StreamOutput.pSODeclaration) {
        D3D12_SO_DECLARATION_ENTRY *e = put(&w, s->StreamOutput.pSODeclaration, sizeof *e * s->StreamOutput.NumEntries);
        for (UINT i = 0; i < s->StreamOutput.NumEntries; i++) if (e[i].SemanticName) e[i].SemanticName = put(&w, e[i].SemanticName, strlen(e[i].SemanticName) + 1);
        d->StreamOutput.pSODeclaration = e;
    }
    if (s->StreamOutput.pBufferStrides) d->StreamOutput.pBufferStrides = put(&w, s->StreamOutput.pBufferStrides, sizeof(UINT) * s->StreamOutput.NumStrides);
    if (s->CachedPSO.pCachedBlob) d->CachedPSO.pCachedBlob = put(&w, s->CachedPSO.pCachedBlob, s->CachedPSO.CachedBlobSizeInBytes);
    *blob = b;
    return 1;
}

/* ---------------------------------------------------------------- builders */
static void proxy_free(ApsoProxy *x) {
    ID3D12PipelineState *r = atomic_exchange(&x->real, NULL);
    if (r) r->lpVtbl->Release(r);
    x->magic = 0;
    free(x->blob); free(x);
}
static void *builder(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_mu);
        while (!g_head) pthread_cond_wait(&g_cv, &g_mu);
        ApsoProxy *x = g_head; g_head = x->next; if (!g_head) g_tail = NULL;
        pthread_mutex_unlock(&g_mu);
        ID3D12PipelineState *real = NULL;
        HRESULT r = E_FAIL;
        if (!atomic_load(&x->orphan)) {
            uint64_t t0 = now_ns();
            r = x->create(x->device, &x->desc, &G_PipelineState, (void **)&real);
            uint64_t dt = now_ns() - t0;
            atomic_fetch_add(&g_build_ns, dt); atomic_fetch_add(&g_timed, 1);
            unsigned long long m = atomic_load(&g_max_ns); while (dt > m && !atomic_compare_exchange_weak(&g_max_ns, &m, dt)) {}
        }
        if (x->desc.pRootSignature) { ID3D12RootSignature *rs = x->desc.pRootSignature; x->desc.pRootSignature = NULL; rs->lpVtbl->Release(rs); }
        free(x->blob); x->blob = NULL;
        if (r >= 0 && real) { atomic_store(&x->real, real); atomic_fetch_add(&g_built, 1); }
        else if (atomic_load(&x->orphan)) atomic_fetch_add(&g_dropped, 1);
        else { atomic_fetch_add(&g_failed, 1); br12_failed("ID3D12Device_CreateGraphicsPipelineState (background)", r, NULL); }
        pthread_mutex_lock(&g_mu);
        atomic_store(&x->state, r >= 0 && real ? 1 : 2);
        int orphan = atomic_load(&x->orphan);
        pthread_cond_broadcast(&g_done);
        pthread_mutex_unlock(&g_mu);
        if (orphan) proxy_free(x);           /* released while building: nobody else holds it */
    }
    return NULL;
}
static void start_builders(void) {
    if (g_started) return;
    pthread_mutex_lock(&g_mu);
    if (!g_started) {
        const char *e = getenv("RT64_PSO_THREADS"); int n = e ? atoi(e) : 2; if (n < 1 || n > 6) n = 2;
        for (int i = 0; i < n; i++) { pthread_t t; pthread_attr_t a; pthread_attr_init(&a); pthread_attr_setstacksize(&a, 4u << 20);
                                      pthread_create(&t, &a, builder, NULL); pthread_detach(t); pthread_attr_destroy(&a); }
        g_started = 1;
        LOG("d3d12: %d background pipeline builders", n);
    }
    pthread_mutex_unlock(&g_mu);
}
static void wait_built(ApsoProxy *x) {
    if (atomic_load(&x->state)) return;
    atomic_fetch_add(&g_waited, 1);
    pthread_mutex_lock(&g_mu);
    while (!atomic_load(&x->state)) pthread_cond_wait(&g_done, &g_mu);
    pthread_mutex_unlock(&g_mu);
}

/* ---------------------------------------------------------------- the stand-in object */
static HRESULT STDMETHODCALLTYPE p_QueryInterface(ID3D12PipelineState *iface, REFIID riid, void **out) {
    ApsoProxy *x = (ApsoProxy *)iface;
    if (!out) return E_POINTER;
    if (riid && (same(riid, &G_PipelineState) || same(riid, &G_Pageable) || same(riid, &G_DeviceChild) || same(riid, &G_Object) || same(riid, &G_IUnknown))) {
        atomic_fetch_add(&x->refs, 1); *out = iface; return S_OK;
    }
    *out = NULL; return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE p_AddRef(ID3D12PipelineState *iface) { return (ULONG)atomic_fetch_add(&((ApsoProxy *)iface)->refs, 1) + 1; }
static ULONG STDMETHODCALLTYPE p_Release(ID3D12PipelineState *iface) {
    ApsoProxy *x = (ApsoProxy *)iface;
    int n = atomic_fetch_sub(&x->refs, 1) - 1;
    if (n == 0) {
        pthread_mutex_lock(&g_mu);
        int building = !atomic_load(&x->state);
        if (building) atomic_store(&x->orphan, 1);      /* the builder frees it when done */
        pthread_mutex_unlock(&g_mu);
        if (!building) proxy_free(x);
    }
    return (ULONG)(n < 0 ? 0 : n);
}
static ID3D12PipelineState *real_wait(ID3D12PipelineState *iface) { ApsoProxy *x = (ApsoProxy *)iface; wait_built(x); return atomic_load(&x->real); }
static HRESULT STDMETHODCALLTYPE p_GetPrivateData(ID3D12PipelineState *iface, REFGUID g, UINT *size, void *data) {
    ID3D12PipelineState *r = real_wait(iface); return r ? r->lpVtbl->GetPrivateData(r, g, size, data) : E_FAIL; }
static HRESULT STDMETHODCALLTYPE p_SetPrivateData(ID3D12PipelineState *iface, REFGUID g, UINT size, const void *data) {
    ID3D12PipelineState *r = real_wait(iface); return r ? r->lpVtbl->SetPrivateData(r, g, size, data) : S_OK; }
static HRESULT STDMETHODCALLTYPE p_SetPrivateDataInterface(ID3D12PipelineState *iface, REFGUID g, const IUnknown *data) {
    ID3D12PipelineState *r = real_wait(iface); return r ? r->lpVtbl->SetPrivateDataInterface(r, g, data) : S_OK; }
static HRESULT STDMETHODCALLTYPE p_SetName(ID3D12PipelineState *iface, const WCHAR *name) {
    ApsoProxy *x = (ApsoProxy *)iface; ID3D12PipelineState *r = atomic_load(&x->real);
    return r ? r->lpVtbl->SetName(r, name) : S_OK;                  /* names are only for debugging: not worth a wait */
}
static HRESULT STDMETHODCALLTYPE p_GetDevice(ID3D12PipelineState *iface, REFIID riid, void **dev) {
    ApsoProxy *x = (ApsoProxy *)iface; return x->device->lpVtbl->QueryInterface(x->device, riid, dev);
}
static HRESULT STDMETHODCALLTYPE p_GetCachedBlob(ID3D12PipelineState *iface, ID3DBlob **blob) {
    ID3D12PipelineState *r = real_wait(iface); if (!r) { if (blob) *blob = NULL; return E_FAIL; }
    return r->lpVtbl->GetCachedBlob(r, blob);
}
static const ID3D12PipelineStateVtbl g_vtbl = {
    p_QueryInterface, p_AddRef, p_Release, p_GetPrivateData, p_SetPrivateData, p_SetPrivateDataInterface, p_SetName, p_GetDevice, p_GetCachedBlob
};

/* CreateGraphicsPipelineState: 1 if it was handled here (stand-in made, *hr set), 0 to build it now. */
int br12_apso_create(void *device, void *fn, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *d, REFIID riid, void **out, HRESULT *hr) {
    if (!br12_apso_on() || !d || !out || !riid) return 0;
    if (!same(riid, &G_PipelineState)) return 0;
    ApsoProxy *x = calloc(1, sizeof *x);
    if (!x) return 0;
    if (!apso_copy_desc(d, &x->desc, &x->blob)) { free(x); return 0; }
    x->vtbl = &g_vtbl; x->magic = APSO_MAGIC; x->refs = 1;
    x->device = device; x->create = (CreateGfxFn)fn; x->queued_ns = now_ns();
    if (x->desc.pRootSignature) x->desc.pRootSignature->lpVtbl->AddRef(x->desc.pRootSignature);
    br12_register(x, B12_ID3D12PipelineState);
    start_builders();
    pthread_mutex_lock(&g_mu);
    if (g_tail) g_tail->next = x; else g_head = x;
    g_tail = x;
    pthread_cond_signal(&g_cv);
    pthread_mutex_unlock(&g_mu);
    atomic_fetch_add(&g_queued, 1);
    *out = x; *hr = S_OK;
    return 1;
}

/* ---------------------------------------------------------------- command lists: draws wait */
#define CL_N 1024
static _Atomic uintptr_t g_cl_key[CL_N];
static _Atomic unsigned char g_cl_wait[CL_N];
static int cl_slot(uintptr_t cl, int add) {
    for (unsigned i = (unsigned)(((uint64_t)cl >> 4) * 0x9E3779B97F4A7C15ull >> 40) & (CL_N - 1), n = 0; n < CL_N; i = (i + 1) & (CL_N - 1), n++) {
        uintptr_t k = atomic_load_explicit(&g_cl_key[i], memory_order_acquire);
        if (k == cl) return (int)i;
        if (!k) { if (!add) return -1; uintptr_t z = 0; if (atomic_compare_exchange_strong(&g_cl_key[i], &z, cl) || z == cl) return (int)i; }
    }
    return -1;
}
static void cl_set(void *cl, int wait) {
    int i = cl_slot((uintptr_t)cl, wait);
    if (i >= 0) atomic_store_explicit(&g_cl_wait[i], (unsigned char)wait, memory_order_relaxed);
}
int br12_apso_skip(void *cl) {
    if (g_on != 1) return 0;
    int i = cl_slot((uintptr_t)cl, 0);
    return i >= 0 && atomic_load_explicit(&g_cl_wait[i], memory_order_relaxed);
}
/* The pipeline to hand to vkd3d for pso (a stand-in or a real one). cl: the command list it is bound
 * to, whose draws wait while it is not built (NULL: no command list). */
void *br12_apso_resolve(void *cl, void *pso) {
    ApsoProxy *x = as_proxy(pso);
    if (!x) { if (cl) cl_set(cl, 0); return pso; }
    /* Until the game's lobby starts (it first opens its prefs save), wait for the build: start-up and
       one-time set-up passes are drawn as the game made them. After that, draws skip instead. */
    if (!rt64_prefs_seen && cl) wait_built(x);
    if (atomic_load_explicit(&x->state, memory_order_acquire) == 1) { if (cl) cl_set(cl, 0); return atomic_load(&x->real); }
    if (cl) { cl_set(cl, 1); atomic_fetch_add(&g_skipped_sets, 1); }
    return NULL;
}
/* where the real object is needed whatever the wait (PipelineLibrary StorePipeline) */
void *br12_apso_real(void *pso) {
    ApsoProxy *x = as_proxy(pso);
    if (!x) return pso;
    wait_built(x);
    return atomic_load(&x->real);
}
void br12_apso_report(void) {
    if (g_on != 1) return;
    static unsigned last_q;
    unsigned q = atomic_load(&g_queued);
    if (q == last_q) return;
    last_q = q;
    unsigned b = atomic_load(&g_built), f = atomic_load(&g_failed), dr = atomic_load(&g_dropped), tm = atomic_load(&g_timed);
    LOG("d3d12: background pipelines: %u asked, %u built, %u failed, %u released before built, %u still building; build time avg %.0f ms, max %.0f ms; %u binds skipped while building, %u calls waited",
        q, b, f, dr, q - b - f - dr, tm ? (double)atomic_load(&g_build_ns) / tm / 1e6 : 0.0, (double)atomic_load(&g_max_ns) / 1e6,
        atomic_load(&g_skipped_sets), atomic_load(&g_waited));
}
