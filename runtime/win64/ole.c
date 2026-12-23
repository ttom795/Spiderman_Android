/* ole32.dll / OLEAUT32.dll for the 64-bit runtime.
 *
 * The game imports 12 ole32 and 3 OLEAUT32 functions (IMPORTS.md). The three
 * drag-and-drop/STGMEDIUM stubs stay in stub_win.c; this file has the rest:
 *   ole32:    CoInitializeEx, CoUninitialize, CoCreateGuid, CoCreateInstance,
 *             CoSetProxyBlanket, CoTaskMemAlloc/Realloc/Free, StringFromCLSID,
 *             StringFromGUID2, CLSIDFromString, IIDFromString, PropVariantClear
 *   oleaut32: SysAllocString(+Len, ByteLen), SysReAllocString(+Len),
 *             SysFreeString, SysStringLen, SysStringByteLen, VariantInit,
 *             VariantClear
 * CoCreateInstance knows no classes unless another part of the runtime adds
 * one with ole_register_class (for example an XAudio2 or MMDevice provider);
 * everything else fails with REGDB_E_CLASSNOTREG and is logged with its CLSID.
 *
 * Memory handed to the game (CoTaskMem, BSTRs) comes from the core's guest
 * heap (rt64_heap_alloc), never Android's malloc (tagged pointers); host tests
 * without the core fall back to malloc. Releasing a COM object held in a
 * VARIANT/PROPVARIANT calls its guest Release through rt64_call_guest. */
#include "win64_shim.h"
#include <stdio.h>
#include <stdlib.h>
#include <sys/random.h>
#include <errno.h>

typedef uint16_t VARTYPE;
typedef WCHAR *BSTR;
#define S_FALSE                ((HRESULT)1)
#define E_INVALIDARG           ((HRESULT)0x80070057)
#define E_OUTOFMEMORY          ((HRESULT)0x8007000E)
#define E_POINTER              ((HRESULT)0x80004003)
#define E_NOINTERFACE          ((HRESULT)0x80004002)
#define REGDB_E_CLASSNOTREG    ((HRESULT)0x80040154)
#define CO_E_CLASSSTRING       ((HRESULT)0x800401F3)
#define CO_E_NOTINITIALIZED    ((HRESULT)0x800401F0)
#define RPC_E_CHANGED_MODE     ((HRESULT)0x80010106)
#define DISP_E_BADVARTYPE      ((HRESULT)0x80020008)
#define COINIT_APARTMENTTHREADED 0x2u

enum { VT_EMPTY = 0, VT_NULL = 1, VT_I2 = 2, VT_I4 = 3, VT_R4 = 4, VT_R8 = 5, VT_CY = 6, VT_DATE = 7, VT_BSTR = 8,
       VT_DISPATCH = 9, VT_ERROR = 10, VT_BOOL = 11, VT_VARIANT = 12, VT_UNKNOWN = 13, VT_DECIMAL = 14,
       VT_I1 = 16, VT_UI1 = 17, VT_UI2 = 18, VT_UI4 = 19, VT_I8 = 20, VT_UI8 = 21, VT_INT = 22, VT_UINT = 23,
       VT_VOID = 24, VT_HRESULT = 25, VT_LPSTR = 30, VT_LPWSTR = 31, VT_FILETIME = 64, VT_BLOB = 65,
       VT_STREAM = 66, VT_STORAGE = 67, VT_STREAMED_OBJECT = 68, VT_STORED_OBJECT = 69, VT_BLOB_OBJECT = 70,
       VT_CF = 71, VT_CLSID = 72, VT_VECTOR = 0x1000, VT_ARRAY = 0x2000, VT_BYREF = 0x4000 };

/* VARIANT and PROPVARIANT: 24 bytes on Win64, vt at 0, the value at 8. */
typedef struct { VARTYPE vt; uint16_t r1, r2, r3; union { void *p; uint64_t u; struct { uint32_t cb; uint8_t *data; } blob; struct { uint32_t n; void *elems; } vec; }; } VAR;
_Static_assert(sizeof(VAR) == 24, "VARIANT is 24 bytes on Win64");

/* --------------------------------------------------------------- memory */
extern void *rt64_heap_alloc(void *heap, uint32_t flags, size_t n) __attribute__((weak));
extern void  rt64_heap_free(void *heap, void *p) __attribute__((weak));
extern size_t rt64_heap_size(void *p) __attribute__((weak));
extern uint64_t rt64_call_guest(uint64_t va, int nargs, const uint64_t *args) __attribute__((weak));
#define HEAP_ZERO_MEMORY 8u

void *w64_CoTaskMemAlloc(size_t n) {
    if (rt64_heap_alloc) return rt64_heap_alloc(NULL, 0, n ? n : 1);
    return malloc(n ? n : 1);
}
void w64_CoTaskMemFree(void *p) {
    if (!p) return;
    if (rt64_heap_free) rt64_heap_free(NULL, p); else free(p);
}
void *w64_CoTaskMemRealloc(void *p, size_t n) {
    if (!p) return w64_CoTaskMemAlloc(n);
    if (!n) { w64_CoTaskMemFree(p); return NULL; }
    if (!rt64_heap_alloc) return realloc(p, n);
    size_t old = rt64_heap_size ? rt64_heap_size(p) : n;
    void *q = rt64_heap_alloc(NULL, 0, n);
    if (!q) return NULL;
    memcpy(q, p, old < n ? old : n);
    rt64_heap_free(NULL, p);
    return q;
}

/* ------------------------------------------------------------ apartments */
static __thread int t_com_count, t_com_model = -1;
HRESULT w64_CoInitializeEx(void *reserved, DWORD coinit) {
    (void)reserved;
    int model = (coinit & COINIT_APARTMENTTHREADED) ? 1 : 0;
    if (t_com_count > 0 && t_com_model != model) return RPC_E_CHANGED_MODE;
    t_com_model = model;
    return t_com_count++ ? S_FALSE : S_OK;
}
void w64_CoUninitialize(void) { if (t_com_count > 0 && --t_com_count == 0) t_com_model = -1; }
HRESULT w64_CoSetProxyBlanket(void *proxy, DWORD authn, DWORD authz, LPWSTR principal, DWORD level,
                              DWORD imp, void *identity, DWORD caps) {
    (void)proxy; (void)authn; (void)authz; (void)principal; (void)level; (void)imp; (void)identity; (void)caps;
    return S_OK;            /* only ever called on proxies this runtime never hands out */
}

/* ----------------------------------------------------------------- GUIDs */
HRESULT w64_CoCreateGuid(GUID *g) {
    if (!g) return E_INVALIDARG;
    uint8_t b[16]; size_t got = 0;
    while (got < 16) { ssize_t r = getrandom(b + got, 16 - got, 0); if (r < 0) { if (errno == EINTR) continue; return E_FAIL; } got += (size_t)r; }
    memcpy(g, b, 16);
    g->Data3 = (uint16_t)((g->Data3 & 0x0FFF) | 0x4000);          /* version 4 */
    g->Data4[0] = (uint8_t)((g->Data4[0] & 0x3F) | 0x80);          /* RFC 4122 variant */
    return S_OK;
}
static void guid_fmt(const GUID *g, WCHAR out[39]) {
    char s[40];
    snprintf(s, sizeof s, "{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}", g->Data1, g->Data2, g->Data3,
             g->Data4[0], g->Data4[1], g->Data4[2], g->Data4[3], g->Data4[4], g->Data4[5], g->Data4[6], g->Data4[7]);
    for (int i = 0; i < 39; i++) out[i] = (WCHAR)(unsigned char)s[i];
}
int w64_StringFromGUID2(const GUID *g, LPWSTR out, int cch) {
    if (!g || !out || cch < 39) return 0;
    guid_fmt(g, out); return 39;
}
HRESULT w64_StringFromCLSID(const GUID *g, LPWSTR *out) {
    if (!out) return E_INVALIDARG;
    *out = NULL;
    if (!g) return E_INVALIDARG;
    WCHAR *w = w64_CoTaskMemAlloc(39 * sizeof(WCHAR));
    if (!w) return E_OUTOFMEMORY;
    guid_fmt(g, w); *out = w;
    return S_OK;
}
static int hexv(WCHAR c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
/* "{XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX}" exactly */
static int guid_parse(LPCWSTR s, GUID *g) {
    static const int groups[] = { 8, 4, 4, 4, 12 };
    if (!s || s[0] != '{') return 0;
    uint8_t b[16]; int nb = 0, pos = 1;
    for (int gi = 0; gi < 5; gi++) {
        for (int i = 0; i < groups[gi]; i += 2) {
            int h = hexv(s[pos]), l = h < 0 ? -1 : hexv(s[pos + 1]);
            if (h < 0 || l < 0) return 0;
            b[nb++] = (uint8_t)(h << 4 | l); pos += 2;
        }
        if (gi < 4) { if (s[pos] != '-') return 0; pos++; }
    }
    if (s[pos] != '}' || s[pos + 1] != 0) return 0;
    g->Data1 = (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3];
    g->Data2 = (uint16_t)(b[4] << 8 | b[5]); g->Data3 = (uint16_t)(b[6] << 8 | b[7]);
    memcpy(g->Data4, b + 8, 8);
    return 1;
}
HRESULT w64_CLSIDFromString(LPCWSTR s, GUID *g) {
    if (!g) return E_INVALIDARG;
    if (!s || !s[0]) { memset(g, 0, sizeof *g); return S_OK; }    /* NULL / "" -> CLSID_NULL */
    if (guid_parse(s, g)) return S_OK;
    memset(g, 0, sizeof *g);
    return CO_E_CLASSSTRING;                                      /* no ProgID registry here */
}
HRESULT w64_IIDFromString(LPCWSTR s, GUID *g) {
    if (!g) return E_INVALIDARG;
    if (!s) { memset(g, 0, sizeof *g); return S_OK; }
    return guid_parse(s, g) ? S_OK : E_INVALIDARG;
}

/* ----------------------------------------------------- CoCreateInstance */
typedef HRESULT (*ole_factory)(const GUID *iid, void **ppv);
static struct { GUID clsid; ole_factory make; } g_classes[16];
static int g_nclasses;
/* For the runtime's own COM providers (host code that builds a guest-visible object). */
int ole_register_class(const GUID *clsid, ole_factory make) {
    if (g_nclasses >= (int)(sizeof g_classes / sizeof *g_classes)) return 0;
    g_classes[g_nclasses].clsid = *clsid; g_classes[g_nclasses].make = make; g_nclasses++;
    return 1;
}
HRESULT w64_CoCreateInstance(const GUID *clsid, void *outer, DWORD ctx, const GUID *iid, void **ppv) {
    (void)ctx;
    if (!ppv) return E_POINTER;
    *ppv = NULL;
    if (!clsid || !iid) return E_INVALIDARG;
    for (int i = 0; i < g_nclasses; i++)
        if (!memcmp(&g_classes[i].clsid, clsid, sizeof *clsid)) {
            if (outer) return (HRESULT)0x80040110;                 /* CLASS_E_NOAGGREGATION */
            return g_classes[i].make(iid, ppv);
        }
    WCHAR wc[39], wi[39]; char c[40], ii[40];
    guid_fmt(clsid, wc); guid_fmt(iid, wi);
    for (int i = 0; i < 39; i++) { c[i] = (char)wc[i]; ii[i] = (char)wi[i]; }
    c[38] = ii[38] = 0;
    w64_log("ole32: CoCreateInstance %s (interface %s): class not provided", c, ii);
    return REGDB_E_CLASSNOTREG;
}

/* --------------------------------------------------------------- BSTRs */
/* Layout as Windows: a 4-byte byte count right before the string, then the
 * characters and a 2-byte terminator. The BSTR itself is 8-byte aligned. */
static BSTR bstr_alloc_bytes(const void *src, uint32_t bytes) {
    uint8_t *m = w64_CoTaskMemAlloc(8 + (size_t)bytes + 2);
    if (!m) return NULL;
    memcpy(m + 4, &bytes, 4);
    if (src) memcpy(m + 8, src, bytes); else memset(m + 8, 0, bytes);
    m[8 + bytes] = m[9 + bytes] = 0;
    return (BSTR)(m + 8);
}
static size_t wlen(LPCWSTR s) { size_t n = 0; while (s[n]) n++; return n; }
BSTR w64_SysAllocString(LPCWSTR s) { return s ? bstr_alloc_bytes(s, (uint32_t)(wlen(s) * 2)) : NULL; }
BSTR w64_SysAllocStringLen(LPCWSTR s, uint32_t n) { return bstr_alloc_bytes(s, n * 2); }
BSTR w64_SysAllocStringByteLen(const char *s, uint32_t n) { return bstr_alloc_bytes(s, n); }
void w64_SysFreeString(BSTR b) { if (b) w64_CoTaskMemFree((uint8_t *)b - 8); }
uint32_t w64_SysStringByteLen(BSTR b) { uint32_t n = 0; if (b) memcpy(&n, (uint8_t *)b - 4, 4); return n; }
uint32_t w64_SysStringLen(BSTR b) { return w64_SysStringByteLen(b) / 2; }
int w64_SysReAllocStringLen(BSTR *pb, LPCWSTR s, uint32_t n) {
    if (!pb) return FALSE;
    BSTR nb = bstr_alloc_bytes(s, n * 2);                 /* s may point into *pb: copy before freeing */
    if (!nb) return FALSE;
    w64_SysFreeString(*pb); *pb = nb;
    return TRUE;
}
int w64_SysReAllocString(BSTR *pb, LPCWSTR s) { return s ? w64_SysReAllocStringLen(pb, s, (uint32_t)wlen(s)) : (pb ? (w64_SysFreeString(*pb), *pb = NULL, TRUE) : FALSE); }

/* ------------------------------------------------------ VARIANT / PROPVARIANT */
static void com_release(void *unk) {                      /* IUnknown::Release, slot 2 of the guest vtable */
    if (!unk) return;
    if (!rt64_call_guest) { w64_log("ole: Release on %p skipped (no core)", unk); return; }
    uint64_t vtbl = *(uint64_t *)unk, release = *(uint64_t *)(vtbl + 16);
    uint64_t arg = (uint64_t)(uintptr_t)unk;
    rt64_call_guest(release, 1, &arg);
}
void w64_VariantInit(VAR *v) { if (v) { memset(v, 0, 8); } }
HRESULT w64_VariantClear(VAR *v) {
    if (!v) return E_INVALIDARG;
    VARTYPE t = v->vt;
    if (t & VT_BYREF) { /* the VARIANT doesn't own it */ }
    else if (t & VT_ARRAY) { w64_log("oleaut32: VariantClear of a SAFEARRAY (vt 0x%x) not supported; leaked", t); }
    else switch (t) {
        case VT_BSTR: w64_SysFreeString((BSTR)v->p); break;
        case VT_DISPATCH: case VT_UNKNOWN: com_release(v->p); break;
        case VT_EMPTY: case VT_NULL: case VT_I2: case VT_I4: case VT_R4: case VT_R8: case VT_CY: case VT_DATE:
        case VT_ERROR: case VT_BOOL: case VT_DECIMAL: case VT_I1: case VT_UI1: case VT_UI2: case VT_UI4:
        case VT_I8: case VT_UI8: case VT_INT: case VT_UINT: case VT_HRESULT: case VT_VOID: break;
        default: return DISP_E_BADVARTYPE;
    }
    v->vt = VT_EMPTY;
    return S_OK;
}
HRESULT w64_PropVariantClear(VAR *v) {
    if (!v) return S_OK;
    VARTYPE t = v->vt;
    if (t & (VT_BYREF | VT_ARRAY)) {
        if (t & VT_ARRAY) w64_log("ole32: PropVariantClear of a SAFEARRAY (vt 0x%x) not supported; leaked", t);
    } else if (t & VT_VECTOR) {
        VARTYPE e = t & 0x0FFF;
        if (e == VT_LPWSTR || e == VT_LPSTR || e == VT_BSTR) {
            void **items = v->vec.elems;
            for (uint32_t i = 0; items && i < v->vec.n; i++) { if (e == VT_BSTR) w64_SysFreeString(items[i]); else w64_CoTaskMemFree(items[i]); }
        } else if (e == VT_VARIANT) {
            VAR *items = v->vec.elems;
            for (uint32_t i = 0; items && i < v->vec.n; i++) w64_PropVariantClear(&items[i]);
        }
        w64_CoTaskMemFree(v->vec.elems);
    } else switch (t) {
        case VT_LPSTR: case VT_LPWSTR: case VT_CLSID: case VT_CF: w64_CoTaskMemFree(v->p); break;
        case VT_BSTR: w64_SysFreeString((BSTR)v->p); break;
        case VT_BLOB: case VT_BLOB_OBJECT: w64_CoTaskMemFree(v->blob.data); break;
        case VT_UNKNOWN: case VT_DISPATCH: case VT_STREAM: case VT_STREAMED_OBJECT:
        case VT_STORAGE: case VT_STORED_OBJECT: com_release(v->p); break;
        default: break;                                     /* plain values own nothing */
    }
    memset(v, 0, sizeof *v);
    return S_OK;
}

const W64Shim w64_ole_shims[] = {
    W64_SHIM("ole32.dll", CoInitializeEx),   W64_SHIM("ole32.dll", CoUninitialize),
    W64_SHIM("ole32.dll", CoCreateGuid),     W64_SHIM("ole32.dll", CoCreateInstance),
    W64_SHIM("ole32.dll", CoSetProxyBlanket),
    W64_SHIM("ole32.dll", CoTaskMemAlloc),   W64_SHIM("ole32.dll", CoTaskMemRealloc), W64_SHIM("ole32.dll", CoTaskMemFree),
    W64_SHIM("ole32.dll", StringFromCLSID),  W64_SHIM("ole32.dll", StringFromGUID2),
    W64_SHIM("ole32.dll", CLSIDFromString),  W64_SHIM("ole32.dll", IIDFromString),
    W64_SHIM("ole32.dll", PropVariantClear),
    W64_SHIM("OLEAUT32.dll", SysAllocString), W64_SHIM("OLEAUT32.dll", SysAllocStringLen),
    W64_SHIM("OLEAUT32.dll", SysAllocStringByteLen), W64_SHIM("OLEAUT32.dll", SysReAllocString),
    W64_SHIM("OLEAUT32.dll", SysReAllocStringLen), W64_SHIM("OLEAUT32.dll", SysFreeString),
    W64_SHIM("OLEAUT32.dll", SysStringLen),  W64_SHIM("OLEAUT32.dll", SysStringByteLen),
    W64_SHIM("OLEAUT32.dll", VariantInit),   W64_SHIM("OLEAUT32.dll", VariantClear),
    { NULL, NULL, NULL }
};

extern void rt64_register_shims(const W64Shim *table, int prio) __attribute__((weak));
static void __attribute__((constructor)) ole_register(void) {
    if (rt64_register_shims) rt64_register_shims(w64_ole_shims, 20 /* RT64_PRIO_REAL */);
}
