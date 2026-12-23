/* D3DCompiler_47.dll for the 64-bit Spider-Man runtime: D3DCompile from
 * precompiled blobs.
 *
 * NxD3D11Driver won't start unless D3DCompiler_47.dll loads and D3DCompile
 * works (exe 0x141cbd1ac). The game compiles exactly six shaders at run time,
 * all from one built-in HLSL string (0x144f369a0, 0x594 bytes): QuadVertexShader
 * (vs_4_0) and QuadPixelShader{Color,Border,Texture,Gamma,GammaHDR} (ps_4_0),
 * with no source name, defines or include handler and flags 0/0
 * (0x141cb9e9b..0x141cba05b; the D3D12 driver at 0x141cba6e1 asks for the same
 * six). "vs_4_0" and "ps_4_0" appear nowhere else in the exe, and the game's
 * material shaders ship precompiled in its data, so nothing else is compiled.
 *
 * tools/dll64/bake_quad.sh compiles those six with the user's own
 * d3dcompiler_47.dll (under Wine on a PC) into gen64/d3dc_quad_blobs.c, and
 * this file hands the bytes back, matched on a hash of the source, the entry
 * point, the target and the flags. Any other request fails with E_FAIL and an
 * error blob naming it, and is logged, so a new shader shows up at once. If
 * the generated file is missing, every call fails the same way (weak symbols).
 *
 * The blobs are COM objects whose vtable holds plain C functions, like the
 * Steam stub's interfaces (the runtime calls host functions met in guest
 * vtables directly). Guest pointers are host pointers. */
#include <pthread.h>
#include "rt64.h"
#include "win64_shim.h"
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>

typedef struct { const char *entry, *target; const uint8_t *data; uint32_t size; } D3dcBlob;
/* gen64/d3dc_quad_blobs.c (generated, never committed) */
extern const uint64_t d3dc_quad_src_hash __attribute__((weak));
extern const uint32_t d3dc_quad_src_size __attribute__((weak));
extern const D3dcBlob d3dc_quad_blobs[] __attribute__((weak));

#define E_INVALIDARG   ((HRESULT)0x80070057)
#define E_NOINTERFACE  ((HRESULT)0x80004002)
#define E_OUTOFMEMORY  ((HRESULT)0x8007000E)

/* ------------------------------------------------------------------ ID3DBlob */
typedef struct Blob Blob;
typedef struct {
    HRESULT (*QueryInterface)(Blob *, const GUID *, void **);
    uint32_t (*AddRef)(Blob *);
    uint32_t (*Release)(Blob *);
    void *(*GetBufferPointer)(Blob *);
    size_t (*GetBufferSize)(Blob *);
} BlobVtbl;
/* The game calls the blob's methods itself, so its vtable must hold guest-callable thunks (the
 * "d3dblob_vt" pseudo-module below), not host function pointers. */
struct Blob { const uint64_t *vt; _Atomic uint32_t refs; size_t size; uint8_t data[]; };

/* IID_IUnknown {00000000-0000-0000-C000-000000000046}, IID_ID3D10Blob {8BA5FB08-5195-40e2-AC58-0D989C3A0102} */
static const GUID IID_IUnknown_ = { 0x00000000, 0x0000, 0x0000, { 0xC0, 0, 0, 0, 0, 0, 0, 0x46 } };
static const GUID IID_ID3DBlob_ = { 0x8BA5FB08, 0x5195, 0x40e2, { 0xAC, 0x58, 0x0D, 0x98, 0x9C, 0x3A, 0x01, 0x02 } };

static uint32_t blob_AddRef(Blob *b) { return atomic_fetch_add(&b->refs, 1) + 1; }
static uint32_t blob_Release(Blob *b) {
    uint32_t r = atomic_fetch_sub(&b->refs, 1) - 1;
    if (!r) free(b);
    return r;
}
static HRESULT blob_QueryInterface(Blob *b, const GUID *iid, void **out) {
    if (!out) return E_INVALIDARG;
    if (iid && (!memcmp(iid, &IID_IUnknown_, sizeof *iid) || !memcmp(iid, &IID_ID3DBlob_, sizeof *iid))) {
        blob_AddRef(b); *out = b; return S_OK;
    }
    *out = NULL; return E_NOINTERFACE;
}
static void *blob_GetBufferPointer(Blob *b) { return b->data; }
static size_t blob_GetBufferSize(Blob *b) { return b->size; }
#define BLOB_DLL "d3dblob_vt"
static const uint64_t *blob_vt(void) {
    static uint64_t *vt;
    if (!vt) {
        static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
        pthread_mutex_lock(&m);
        if (!vt) {
            uint64_t *t = rt64_heap_alloc(NULL, 8 /* HEAP_ZERO_MEMORY */, 5 * sizeof(uint64_t));
            t[0] = rt64_thunk_of(BLOB_DLL, "QueryInterface"); t[1] = rt64_thunk_of(BLOB_DLL, "AddRef");
            t[2] = rt64_thunk_of(BLOB_DLL, "Release");        t[3] = rt64_thunk_of(BLOB_DLL, "GetBufferPointer");
            t[4] = rt64_thunk_of(BLOB_DLL, "GetBufferSize");
            __atomic_store_n(&vt, t, __ATOMIC_RELEASE);
        }
        pthread_mutex_unlock(&m);
    }
    return vt;
}

static Blob *blob_new(const void *data, size_t size) {
    Blob *b = malloc(sizeof *b + size + 1);
    if (!b) return NULL;
    b->vt = blob_vt(); atomic_init(&b->refs, 1); b->size = size;
    if (size) memcpy(b->data, data, size);
    b->data[size] = 0;
    return b;
}
HRESULT w64_D3DCreateBlob(size_t size, void **out) {
    if (!out) return E_INVALIDARG;
    Blob *b = blob_new(NULL, size);
    if (!b) return E_OUTOFMEMORY;
    memset(b->data, 0, size);
    *out = b; return S_OK;
}

/* ---------------------------------------------------------------- D3DCompile */
static uint64_t fnv1a64(const uint8_t *p, size_t n) {
    uint64_t h = 0xcbf29ce484222325ull;
    while (n--) { h ^= *p++; h *= 0x100000001b3ull; }
    return h;
}

HRESULT w64_D3DCompile(const void *src, size_t size, const char *name, const void *defines, void *include,
                       const char *entry, const char *target, uint32_t flags1, uint32_t flags2,
                       void **code, void **errors) {
    if (code) *code = NULL;
    if (errors) *errors = NULL;
    if (!src || !entry || !target || !code) return E_INVALIDARG;
    uint64_t h = fnv1a64(src, size);
    int src_ok = &d3dc_quad_src_hash && &d3dc_quad_blobs && d3dc_quad_src_size == size && d3dc_quad_src_hash == h;
    if (src_ok && !defines && !include && !flags1 && !flags2) {
        for (const D3dcBlob *b = d3dc_quad_blobs; b->entry; b++)
            if (!strcmp(b->entry, entry) && !strcmp(b->target, target)) {
                Blob *out = blob_new(b->data, b->size);
                if (!out) return E_OUTOFMEMORY;
                *code = out;
                w64_log("d3dcompile: %s %s from the baked blob (%u bytes)", entry, target, b->size);
                return S_OK;
            }
    }
    char msg[512];
    snprintf(msg, sizeof msg, "D3DCompile: no precompiled shader for %s (%s), source %zu bytes hash %016llx%s%s, "
             "name %s, defines %s, include %s, flags %#x/%#x. Run tools/dll64/bake_quad.sh.",
             entry, target, size, (unsigned long long)h, src_ok ? "" : " (unknown source)",
             &d3dc_quad_blobs ? "" : " (gen64/d3dc_quad_blobs.c not built in)",
             name ? name : "-", defines ? "yes" : "-", include ? "yes" : "-", flags1, flags2);
    w64_log("%s", msg);
    if (errors) *errors = blob_new(msg, strlen(msg));
    return E_FAIL;
}

const W64Shim w64_d3dc_shims[] = {
    W64_SHIM("D3DCompiler_47.dll", D3DCompile),
    W64_SHIM("D3DCompiler_47.dll", D3DCreateBlob),
    { BLOB_DLL, "QueryInterface", (W64Fn)blob_QueryInterface }, { BLOB_DLL, "AddRef", (W64Fn)blob_AddRef },
    { BLOB_DLL, "Release", (W64Fn)blob_Release }, { BLOB_DLL, "GetBufferPointer", (W64Fn)blob_GetBufferPointer },
    { BLOB_DLL, "GetBufferSize", (W64Fn)blob_GetBufferSize },
    { NULL, NULL, NULL }
};
