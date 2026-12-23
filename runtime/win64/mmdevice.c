/* MMDeviceEnumerator (Windows audio endpoints) for CoCreateInstance.
 *
 * The game's movie system (f_1417A4680) creates CLSID_MMDeviceEnumerator and
 * calls IMMDeviceEnumerator::GetDefaultAudioEndpoint on it without checking
 * that CoCreateInstance worked, so a missing class is a NULL call. It does
 * handle "no audio device" (E_NOTFOUND from GetDefaultAudioEndpoint), so this
 * enumerator reports an empty endpoint list: no endpoints, no default device,
 * notification callbacks accepted and never called.
 *
 * The game calls the methods itself, so the vtables hold guest-callable thunks
 * of the "mmdevice_vt" pseudo-module (as d3dcompile.c does for its blobs). */
#include "win64_shim.h"
#include <stdatomic.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#define E_POINTER     ((HRESULT)0x80004003)
#define E_NOINTERFACE ((HRESULT)0x80004002)
#define E_INVALIDARG  ((HRESULT)0x80070057)
#define E_NOTFOUND    ((HRESULT)0x80070490)                  /* HRESULT_FROM_WIN32(ERROR_NOT_FOUND) */
#define E_OUTOFMEMORY ((HRESULT)0x8007000E)

extern void *rt64_heap_alloc(void *heap, uint32_t flags, size_t n) __attribute__((weak));
extern void  rt64_heap_free(void *heap, void *p) __attribute__((weak));
extern uint64_t rt64_thunk_of(const char *dll, const char *name) __attribute__((weak));
typedef HRESULT (*ole_factory)(const GUID *iid, void **ppv);
int ole_register_class(const GUID *clsid, ole_factory make);
extern void rt64_register_shims(const W64Shim *table, int prio) __attribute__((weak));

static const GUID CLSID_MMDeviceEnumerator_ = { 0xBCDE0395, 0xE52F, 0x467C, { 0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E } };
static const GUID IID_IMMDeviceEnumerator_  = { 0xA95664D2, 0x9614, 0x4F35, { 0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6 } };
static const GUID IID_IMMDeviceCollection_  = { 0x0BD7A1BE, 0x7A1A, 0x44DB, { 0x83, 0x97, 0xCC, 0x53, 0x92, 0x38, 0x7B, 0x5E } };
static const GUID IID_IUnknown_             = { 0x00000000, 0x0000, 0x0000, { 0xC0, 0, 0, 0, 0, 0, 0, 0x46 } };

#define VT_DLL "mmdevice_vt"
typedef struct { const uint64_t *vt; _Atomic uint32_t refs; const GUID *iid; } Obj;

static Obj *obj_new(const uint64_t *vt, const GUID *iid) {
    Obj *o = rt64_heap_alloc ? rt64_heap_alloc(NULL, 8, sizeof *o) : calloc(1, sizeof *o);
    if (!o) return NULL;
    o->vt = vt; atomic_init(&o->refs, 1); o->iid = iid;
    return o;
}
static uint32_t o_AddRef(Obj *o) { return atomic_fetch_add(&o->refs, 1) + 1; }
static uint32_t o_Release(Obj *o) {
    uint32_t r = atomic_fetch_sub(&o->refs, 1) - 1;
    if (!r) { if (rt64_heap_free) rt64_heap_free(NULL, o); else free(o); }
    return r;
}
static HRESULT o_QueryInterface(Obj *o, const GUID *iid, void **out) {
    if (!out) return E_POINTER;
    if (iid && (!memcmp(iid, &IID_IUnknown_, sizeof *iid) || !memcmp(iid, o->iid, sizeof *iid))) {
        o_AddRef(o); *out = o; return S_OK;
    }
    *out = NULL; return E_NOINTERFACE;
}

/* IMMDeviceCollection: always empty */
static HRESULT col_GetCount(Obj *o, uint32_t *n) { (void)o; if (!n) return E_POINTER; *n = 0; return S_OK; }
static HRESULT col_Item(Obj *o, uint32_t i, void **dev) { (void)o; (void)i; if (dev) *dev = NULL; return E_INVALIDARG; }

static const uint64_t *table(const char *const *names, int n, uint64_t **slot) {
    static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&m);
    if (!*slot) {
        uint64_t *t = rt64_heap_alloc ? rt64_heap_alloc(NULL, 8, n * sizeof(uint64_t)) : calloc(n, sizeof(uint64_t));
        for (int i = 0; i < n; i++) t[i] = rt64_thunk_of ? rt64_thunk_of(VT_DLL, names[i]) : 0;
        *slot = t;
    }
    pthread_mutex_unlock(&m);
    return *slot;
}
static const uint64_t *col_vt(void) {
    static uint64_t *vt;
    static const char *const names[] = { "QueryInterface", "AddRef", "Release", "Col.GetCount", "Col.Item" };
    return table(names, 5, &vt);
}

/* IMMDeviceEnumerator */
static HRESULT en_EnumAudioEndpoints(Obj *o, int flow, uint32_t mask, void **out) {
    (void)o; (void)flow; (void)mask;
    if (!out) return E_POINTER;
    *out = obj_new(col_vt(), &IID_IMMDeviceCollection_);
    return *out ? S_OK : E_OUTOFMEMORY;
}
static HRESULT en_GetDefaultAudioEndpoint(Obj *o, int flow, int role, void **out) {
    (void)o;
    if (!out) return E_POINTER;
    *out = NULL;
    static int said;
    if (!said) { said = 1; w64_log("mmdevice: GetDefaultAudioEndpoint(flow %d, role %d) -> no audio device", flow, role); }
    return E_NOTFOUND;
}
static HRESULT en_GetDevice(Obj *o, const WCHAR *id, void **out) { (void)o; (void)id; if (out) *out = NULL; return E_NOTFOUND; }
static HRESULT en_RegisterCallback(Obj *o, void *client) { (void)o; return client ? S_OK : E_POINTER; }
static const uint64_t *en_vt(void) {
    static uint64_t *vt;
    static const char *const names[] = { "QueryInterface", "AddRef", "Release", "En.EnumAudioEndpoints",
        "En.GetDefaultAudioEndpoint", "En.GetDevice", "En.RegisterEndpointNotificationCallback",
        "En.UnregisterEndpointNotificationCallback" };
    return table(names, 8, &vt);
}
static HRESULT make_enumerator(const GUID *iid, void **ppv) {
    if (memcmp(iid, &IID_IMMDeviceEnumerator_, sizeof *iid) && memcmp(iid, &IID_IUnknown_, sizeof *iid)) return E_NOINTERFACE;
    *ppv = obj_new(en_vt(), &IID_IMMDeviceEnumerator_);
    return *ppv ? S_OK : E_OUTOFMEMORY;
}

const W64Shim w64_mmdevice_shims[] = {
    { VT_DLL, "QueryInterface", (W64Fn)o_QueryInterface }, { VT_DLL, "AddRef", (W64Fn)o_AddRef },
    { VT_DLL, "Release", (W64Fn)o_Release },
    { VT_DLL, "Col.GetCount", (W64Fn)col_GetCount }, { VT_DLL, "Col.Item", (W64Fn)col_Item },
    { VT_DLL, "En.EnumAudioEndpoints", (W64Fn)en_EnumAudioEndpoints },
    { VT_DLL, "En.GetDefaultAudioEndpoint", (W64Fn)en_GetDefaultAudioEndpoint },
    { VT_DLL, "En.GetDevice", (W64Fn)en_GetDevice },
    { VT_DLL, "En.RegisterEndpointNotificationCallback", (W64Fn)en_RegisterCallback },
    { VT_DLL, "En.UnregisterEndpointNotificationCallback", (W64Fn)en_RegisterCallback },
    { NULL, NULL, NULL }
};
static void __attribute__((constructor)) mmdevice_register(void) {
    if (rt64_register_shims) rt64_register_shims(w64_mmdevice_shims, 20 /* RT64_PRIO_REAL */);
    ole_register_class(&CLSID_MMDeviceEnumerator_, make_enumerator);
}
