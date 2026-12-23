/* Host test for runtime/win64/ole.c.
 *   cc -O2 -D_GNU_SOURCE -I runtime/win64 runtime/win64/test/ole_test.c runtime/win64/ole.c -lpthread -o ole_test && ./ole_test */
#include "win64_shim.h"
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <pthread.h>

typedef WCHAR *BSTR;
typedef struct { uint16_t vt, r1, r2, r3; union { void *p; uint64_t u; struct { uint32_t cb; uint8_t *data; } blob; struct { uint32_t n; void *elems; } vec; }; } VAR;
HRESULT w64_CoInitializeEx(void *, DWORD); void w64_CoUninitialize(void);
HRESULT w64_CoCreateGuid(GUID *); HRESULT w64_CoCreateInstance(const GUID *, void *, DWORD, const GUID *, void **);
void *w64_CoTaskMemAlloc(size_t); void *w64_CoTaskMemRealloc(void *, size_t); void w64_CoTaskMemFree(void *);
HRESULT w64_StringFromCLSID(const GUID *, LPWSTR *); int w64_StringFromGUID2(const GUID *, LPWSTR, int);
HRESULT w64_CLSIDFromString(LPCWSTR, GUID *); HRESULT w64_IIDFromString(LPCWSTR, GUID *);
HRESULT w64_PropVariantClear(VAR *); void w64_VariantInit(VAR *); HRESULT w64_VariantClear(VAR *);
BSTR w64_SysAllocString(LPCWSTR); BSTR w64_SysAllocStringLen(LPCWSTR, uint32_t); BSTR w64_SysAllocStringByteLen(const char *, uint32_t);
void w64_SysFreeString(BSTR); uint32_t w64_SysStringLen(BSTR); uint32_t w64_SysStringByteLen(BSTR);
int w64_SysReAllocString(BSTR *, LPCWSTR); int w64_SysReAllocStringLen(BSTR *, LPCWSTR, uint32_t);
typedef HRESULT (*ole_factory)(const GUID *, void **); int ole_register_class(const GUID *, ole_factory);

static int nlog;
void w64_log(const char *f, ...) { va_list a; va_start(a, f); fputs("  [log] ", stdout); vprintf(f, a); va_end(a); putchar('\n'); nlog++; }
void w64_set_last_error(DWORD e) { (void)e; }
static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)
static const WCHAR *W(const char *s) { static WCHAR ring[8][80]; static int n; WCHAR *w = ring[n++ & 7]; int i = 0; for (; s[i]; i++) w[i] = (WCHAR)s[i]; w[i] = 0; return w; }
static int weq(const WCHAR *w, const char *s) { for (; *s; s++, w++) if (*w != (WCHAR)*s) return 0; return *w == 0; }

static HRESULT fake_factory(const GUID *iid, void **ppv) { (void)iid; *ppv = (void *)0x1234; return S_OK; }
static void *other_thread(void *arg) {               /* apartments are per thread */
    (void)arg;
    int *r = malloc(sizeof(int) * 2);
    r[0] = w64_CoInitializeEx(NULL, 2); r[1] = w64_CoInitializeEx(NULL, 2);
    w64_CoUninitialize(); w64_CoUninitialize();
    return r;
}

int main(void) {
    /* ---- apartments */
    CHECK(w64_CoInitializeEx(NULL, 0) == S_OK);
    CHECK(w64_CoInitializeEx(NULL, 0) == 1);                              /* S_FALSE: already */
    CHECK(w64_CoInitializeEx(NULL, 2) == (HRESULT)0x80010106);           /* RPC_E_CHANGED_MODE */
    pthread_t t; void *res; pthread_create(&t, NULL, other_thread, NULL); pthread_join(t, &res);
    CHECK(((int *)res)[0] == S_OK && ((int *)res)[1] == 1); free(res);
    w64_CoUninitialize(); w64_CoUninitialize();
    CHECK(w64_CoInitializeEx(NULL, 2) == S_OK); w64_CoUninitialize();      /* model can change once fully released */

    /* ---- GUIDs */
    GUID g1, g2;
    CHECK(w64_CoCreateGuid(&g1) == S_OK && w64_CoCreateGuid(&g2) == S_OK && memcmp(&g1, &g2, 16));
    CHECK((g1.Data3 >> 12) == 4 && (g1.Data4[0] & 0xC0) == 0x80);
    CHECK(w64_CoCreateGuid(NULL) == (HRESULT)0x80070057);
    GUID known = { 0x2B02E3D9, 0x8E5C, 0x4C5A, { 0x8E, 0x0D, 0x01, 0xA2, 0xB3, 0xC4, 0xD5, 0xE6 } };
    LPWSTR s = NULL;
    CHECK(w64_StringFromCLSID(&known, &s) == S_OK && s && weq(s, "{2B02E3D9-8E5C-4C5A-8E0D-01A2B3C4D5E6}"));
    GUID back;
    CHECK(w64_CLSIDFromString(s, &back) == S_OK && !memcmp(&back, &known, 16));
    w64_CoTaskMemFree(s);
    CHECK(w64_CLSIDFromString(W("{2b02e3d9-8e5c-4c5a-8e0d-01a2b3c4d5e6}"), &back) == S_OK && !memcmp(&back, &known, 16));   /* lower case */
    CHECK(w64_CLSIDFromString(W("{2B02E3D9-8E5C-4C5A-8E0D-01A2B3C4D5E}"), &back) == (HRESULT)0x800401F3);                   /* short */
    CHECK(w64_CLSIDFromString(W("2B02E3D9-8E5C-4C5A-8E0D-01A2B3C4D5E6"), &back) == (HRESULT)0x800401F3);                    /* no braces */
    CHECK(w64_CLSIDFromString(W("Some.ProgID"), &back) == (HRESULT)0x800401F3);
    CHECK(w64_CLSIDFromString(NULL, &back) == S_OK && back.Data1 == 0 && back.Data4[7] == 0);
    CHECK(w64_IIDFromString(W("{2B02E3D9-8E5C-4C5A-8E0D-01A2B3C4D5E6}"), &back) == S_OK && w64_IIDFromString(W("x"), &back) == (HRESULT)0x80070057);
    WCHAR buf[39];
    CHECK(w64_StringFromGUID2(&known, buf, 39) == 39 && buf[0] == '{' && buf[38] == 0 && w64_StringFromGUID2(&known, buf, 38) == 0);

    /* ---- CoCreateInstance */
    void *obj = (void *)1;
    GUID clsid_mmde = { 0xBCDE0395, 0xE52F, 0x467C, { 0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E } };   /* MMDeviceEnumerator */
    int before = nlog;
    CHECK(w64_CoCreateInstance(&clsid_mmde, NULL, 1, &known, &obj) == (HRESULT)0x80040154 && obj == NULL && nlog == before + 1);
    CHECK(w64_CoCreateInstance(&clsid_mmde, NULL, 1, &known, NULL) == (HRESULT)0x80004003);
    CHECK(ole_register_class(&known, fake_factory));
    CHECK(w64_CoCreateInstance(&known, NULL, 1, &known, &obj) == S_OK && obj == (void *)0x1234);

    /* ---- CoTaskMem */
    char *m = w64_CoTaskMemAlloc(10); memcpy(m, "abcdefghi", 10);
    m = w64_CoTaskMemRealloc(m, 100000); CHECK(m && !strcmp(m, "abcdefghi"));
    CHECK(w64_CoTaskMemRealloc(m, 0) == NULL);
    w64_CoTaskMemFree(NULL);

    /* ---- BSTR */
    BSTR b = w64_SysAllocString(W("Spider-Man"));
    CHECK(b && w64_SysStringLen(b) == 10 && w64_SysStringByteLen(b) == 20 && b[10] == 0 && ((uintptr_t)b & 7) == 0);
    uint32_t pre; memcpy(&pre, (uint8_t *)b - 4, 4); CHECK(pre == 20);                                  /* Windows layout */
    CHECK(w64_SysReAllocStringLen(&b, b + 7, 3) && w64_SysStringLen(b) == 3 && weq(b, "Man"));           /* source inside the old string */
    CHECK(w64_SysReAllocString(&b, W("Peter")) && weq(b, "Peter"));
    w64_SysFreeString(b); w64_SysFreeString(NULL);
    CHECK(w64_SysAllocString(NULL) == NULL);
    BSTR z = w64_SysAllocStringLen(NULL, 5); CHECK(z && w64_SysStringLen(z) == 5 && z[0] == 0 && z[5] == 0); w64_SysFreeString(z);
    BSTR by = w64_SysAllocStringByteLen("abc", 3); CHECK(by && w64_SysStringByteLen(by) == 3 && w64_SysStringLen(by) == 1); w64_SysFreeString(by);

    /* ---- VARIANT */
    VAR v; memset(&v, 0xAB, sizeof v);
    w64_VariantInit(&v); CHECK(v.vt == 0);
    v.vt = 8; v.p = w64_SysAllocString(W("x"));
    CHECK(w64_VariantClear(&v) == S_OK && v.vt == 0);
    v.vt = 3; v.u = 42; CHECK(w64_VariantClear(&v) == S_OK && v.vt == 0);
    v.vt = 0x4008; v.p = (void *)0xdead; CHECK(w64_VariantClear(&v) == S_OK && v.vt == 0);                 /* BYREF: not freed */
    v.vt = 0x0FFF; CHECK(w64_VariantClear(&v) == (HRESULT)0x80020008);                                      /* DISP_E_BADVARTYPE */
    CHECK(w64_VariantClear(NULL) == (HRESULT)0x80070057);

    /* ---- PROPVARIANT */
    VAR pv; memset(&pv, 0, sizeof pv);
    pv.vt = 31; pv.p = w64_CoTaskMemAlloc(16); CHECK(w64_PropVariantClear(&pv) == S_OK && pv.vt == 0 && pv.p == NULL);
    pv.vt = 65; pv.blob.cb = 8; pv.blob.data = w64_CoTaskMemAlloc(8); CHECK(w64_PropVariantClear(&pv) == S_OK && pv.blob.data == NULL);
    pv.vt = 0x1000 | 31; pv.vec.n = 2; { void **e = w64_CoTaskMemAlloc(16); e[0] = w64_CoTaskMemAlloc(4); e[1] = w64_CoTaskMemAlloc(4); pv.vec.elems = e; }
    CHECK(w64_PropVariantClear(&pv) == S_OK && pv.vt == 0);
    pv.vt = 19; pv.u = 7; CHECK(w64_PropVariantClear(&pv) == S_OK && pv.u == 0);
    CHECK(w64_PropVariantClear(NULL) == S_OK);

    printf("%d checks, %d failed\n", checks, fails);
    return fails != 0;
}
