/* d3d11_br.h: internal header of the D3D11/DXGI COM bridge (d3d11_bridge.c and
 * the generated d3d11_thunks.c). Compiled as C against dxvk-native's headers
 * (android/app/jni/dxvk/include/native): the bridge calls dxvk objects through
 * their C vtables (lpVtbl), so it cannot include win64_shim.h / rt64.h, which
 * define their own GUID, WCHAR and HRESULT; the few runtime functions it uses
 * are declared here instead (prototypes must match rt64.h). */
#pragma once
#include <stdint.h>
#include <string.h>
#include <windows.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include "../../tools/lift64/x64.h"     /* CPU */

/* ---- from rt64.h (same layout and prototypes) ---- */
typedef struct { const char *dll; const char *name; void (*fn)(void); } BrShim;   /* == W64Shim */
void rt64_register_shims_ex(const BrShim *table, int prio, unsigned flags);
uint64_t rt64_thunk_of(const char *dll, const char *name);
void *rt64_mmap(size_t n);
void rt64_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
uint64_t rt64_call_guest(uint64_t va, int nargs, const uint64_t *args);
void *rt64_thread_current(void);
#define BR_PRIO_REAL   20
#define BR_FLOAT_ARGS  2u        /* W64_FLOAT_ARGS: the shim takes (CPU *) */

/* ---- interfaces (generated) ---- */
typedef struct { const char *name; const GUID *iid; int parent; int nslots; } BrIface;
extern const BrIface br_ifaces[];
extern const int br_niface;
extern const char *const *const br_slots[];
extern const BrShim br_thunks[];

/* ---- argument access: Win64 argument i (0 = this) of the guest call ---- */
static inline uint64_t br_arg(CPU *c, int i) {
    static const int R[4] = { 1, 2, 8, 9 };               /* rcx rdx r8 r9 */
    return i < 4 ? c->r[R[i]] : ((const uint64_t *)(uintptr_t)c->r[4])[i + 1];   /* [rsp] = return address */
}
static inline float br_argf(CPU *c, int i) {
    if (i < 4) return c->xmm[i].f[0];
    uint64_t v = br_arg(c, i); float f; memcpy(&f, &v, 4); return f;
}

/* ---- wrappers ---- */
#define BR_MAX_ARR 128          /* D3D11's largest slot count; larger counts are the KEEP_* sentinels */
void *br_unwrap_this(CPU *c);
void *br_unwrap(uint64_t guest);
void *const *br_unwrap_arr(void **tmp, void *const *guest, UINT n);
void *br_wrap(void *host, int iface);
void br_wrap_arr(void **arr, UINT n, int iface);
void *br_wrap_iid(void *host, REFIID riid);
void br_fix_private_data(UINT *size, void *data);
HWND br_hwnd_in(HWND guest);
HWND br_hwnd_out(HWND host);
LPCWSTR br_wstr(wchar_t *buf, int n, uint64_t guest_utf16);
