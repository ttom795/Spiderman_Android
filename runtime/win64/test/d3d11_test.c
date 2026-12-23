/* Host test of the D3D11/DXGI bridge (d3d11_bridge.c + generated d3d11_thunks.c)
 * against a real dxvk-native (tools/dxvkhost) on lavapipe, in an SDL window.
 *
 * Every call into D3D11/DXGI is made the way lifted code makes it: a guest CPU
 * with the Win64 arguments (rcx/rdx/r8/r9, xmm0-3 for floats, the rest on a
 * guest stack after the return address and shadow space), the target being the
 * thunk VA read from the object's vtable (or the export's thunk), dispatched to
 * the registered (CPU *) shim exactly as core/dispatch.c does. The test
 * provides the few runtime functions the bridge uses (thunks, mmap, log, guest
 * calls for game-owned objects) and a fake HWND for user32.
 *
 * Run: sh runtime/win64/test/d3d11_test.sh */
#define _GNU_SOURCE
#include "../d3d11_br.h"
#include "../d3d11_ifaces.h"
#include <SDL2/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <sys/mman.h>
#include <math.h>

static int checks, fails;
#define CHECK(c) do { checks++; if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

/* ------------------------------------------------- runtime stand-ins */
#define MAXT 8192
static struct { const char *dll, *name; void (*fn)(CPU *); } g_th[MAXT];
static int g_nth;
static uint8_t g_thunk_page[MAXT * 16];          /* thunk VAs point into this (never executed) */
static const BrShim *g_tables[16]; static int g_ntables;
void rt64_register_shims_ex(const BrShim *t, int prio, unsigned flags) { (void)prio; (void)flags; g_tables[g_ntables++] = t; }
uint64_t rt64_thunk_of(const char *dll, const char *name) {
    for (int i = 0; i < g_nth; i++) if (!strcasecmp(g_th[i].dll, dll) && !strcmp(g_th[i].name, name)) return (uint64_t)(uintptr_t)&g_thunk_page[i * 16];
    void (*fn)(CPU *) = NULL;
    for (int t = 0; t < g_ntables && !fn; t++)
        for (const BrShim *e = g_tables[t]; e->name; e++)
            if (!strcasecmp(e->dll, dll) && !strcmp(e->name, name)) { fn = (void (*)(CPU *))e->fn; break; }
    g_th[g_nth].dll = dll; g_th[g_nth].name = name; g_th[g_nth].fn = fn;
    return (uint64_t)(uintptr_t)&g_thunk_page[g_nth++ * 16];
}
void *rt64_mmap(size_t n) { void *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); return p == MAP_FAILED ? NULL : p; }
void rt64_log(const char *fmt, ...) { va_list a; va_start(a, fmt); printf("  [rt] "); vprintf(fmt, a); putchar('\n'); va_end(a); }
void *rt64_thread_current(void) { return (void *)1; }
/* "Guest code": VAs of a game-owned COM object's methods map to host functions here. */
static int g_guest_refs = 1;
static uint64_t g_guest_vt[3];
static uint64_t guest_addref(void) { return ++g_guest_refs; }
static uint64_t guest_release(void) { return --g_guest_refs; }
uint64_t rt64_call_guest(uint64_t va, int nargs, const uint64_t *args) {
    (void)nargs; (void)args;
    if (va == 0x14000a010) return guest_addref();
    if (va == 0x14000a020) return guest_release();
    printf("FAIL: unexpected guest call %#llx\n", (unsigned long long)va); fails++; return 0;
}
static SDL_Window *g_win;
#define FAKE_HWND ((void *)(uintptr_t)0x20010)
void *u32_backend_window(void *hwnd) { return hwnd == FAKE_HWND ? g_win : NULL; }

/* ------------------------------------------------- guest-style calls */
typedef struct { int is_float; uint64_t i; float f; } Arg;
#define I(x) ((Arg){ 0, (uint64_t)(uintptr_t)(x), 0 })
#define F(x) ((Arg){ 1, 0, (x) })
static uint64_t g_stack[64];
static CPU g_cpu;
/* Call the thunk at va with Win64 arguments; returns rax (xmm0 in *fret if given). */
static uint64_t gcall_va(uint64_t va, int n, const Arg *a, float *fret) {
    int idx = (int)((uint8_t *)(uintptr_t)va - g_thunk_page) / 16;
    if (idx < 0 || idx >= g_nth || !g_th[idx].fn) { printf("FAIL: no shim for thunk %s\n", idx >= 0 && idx < g_nth ? g_th[idx].name : "?"); fails++; return 0; }
    CPU *c = &g_cpu; memset(c, 0, sizeof *c);
    static const int R[4] = { 1, 2, 8, 9 };
    memset(g_stack, 0xCD, sizeof g_stack);
    uint64_t *sp = &g_stack[8];
    sp[0] = 0x1400ABCDEull;                           /* return address */
    for (int i = 0; i < n; i++) {
        if (i < 4) { if (a[i].is_float) c->xmm[i].f[0] = a[i].f; else c->r[R[i]] = a[i].i; }
        else if (a[i].is_float) { uint64_t v = 0; memcpy(&v, &a[i].f, 4); sp[i + 1] = v; }
        else sp[i + 1] = a[i].i;
    }
    c->r[4] = (uint64_t)(uintptr_t)sp;
    c->xmm[0].f[0] = -12345.0f;
    g_th[idx].fn(c);
    if (fret) *fret = c->xmm[0].f[0];
    return c->r[0];
}
/* obj->method(args): slot looked up by name in the object's vtable, like the game's compiled call. */
static uint64_t gm(void *obj, const char *iface, const char *method, int n, const Arg *a, float *fret) {
    int k = -1;
    for (int i = 0; i < br_niface; i++) if (!strcmp(br_ifaces[i].name, iface)) k = i;
    int slot = -1;
    char want[128];
    for (int s = 0; k >= 0 && s < br_ifaces[k].nslots; s++) {
        const char *nm = br_slots[k][s]; const char *us = strchr(nm, '_');
        if (us && !strcmp(us + 1, method)) { slot = s; snprintf(want, sizeof want, "%s", nm); }
    }
    if (!strcmp(iface, "IUnknown")) slot = !strcmp(method, "QueryInterface") ? 0 : !strcmp(method, "AddRef") ? 1 : 2;
    if (slot < 0) { printf("FAIL: %s::%s not found\n", iface, method); fails++; return 0; }
    uint64_t vtbl = *(uint64_t *)obj;
    Arg all[16]; all[0] = I(obj); for (int i = 0; i < n; i++) all[i + 1] = a[i];
    return gcall_va(((uint64_t *)(uintptr_t)vtbl)[slot], n + 1, all, fret);
}
#define M(obj, iface, method, ...) ({ Arg a_[] = { I(0), ##__VA_ARGS__ }; gm(obj, #iface, #method, (int)(sizeof a_ / sizeof a_[0]) - 1, a_ + 1, NULL); })
#define X(dll, fn, ...) ({ Arg a_[] = { __VA_ARGS__ }; gcall_va(rt64_thunk_of(dll, fn), (int)(sizeof a_ / sizeof a_[0]), a_, NULL); })
const char *br_debug_iface(const void *wrap);
static int u16eq(const uint16_t *a, const char *b) { for (; *b; a++, b++) if (*a != (uint8_t)*b) return 0; return 1; }
static int u16has(const uint16_t *a, const char *b, int n) {
    for (int i = 0; i < n && a[i]; i++) { int j = 0; while (b[j] && a[i + j] == (uint8_t)b[j]) j++; if (!b[j]) return 1; }
    return 0;
}

static const GUID G_ID3D11Texture2D_ = {0x6f15aaf2, 0xd208, 0x4e89, {0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c}};
static const GUID G_IDXGIFactory1_ = {0x770aae78, 0xf26f, 0x4dba, {0xa8, 0x29, 0x25, 0x3c, 0x83, 0xd1, 0xb3, 0x87}};
static const GUID G_IDXGIDevice_ = {0x54ec77fa, 0x1377, 0x44e6, {0x8c, 0x32, 0x88, 0xfd, 0x5f, 0x44, 0xc8, 0x4c}};
static const GUID G_ID3D11Device_ = {0xdb6f6ddb, 0xac77, 0x4e88, {0x82, 0x53, 0x81, 0x9d, 0xf9, 0xbb, 0xf1, 0x40}};
static const GUID G_priv = {0x12345678, 0x1111, 0x2222, {1, 2, 3, 4, 5, 6, 7, 8}};

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (SDL_Init(SDL_INIT_VIDEO)) { printf("SDL_Init: %s\n", SDL_GetError()); return 2; }
    g_win = SDL_CreateWindow("d3d11 bridge test", 0, 0, 320, 180, SDL_WINDOW_VULKAN);
    if (!g_win) { printf("SDL_CreateWindow: %s\n", SDL_GetError()); return 2; }
    for (const BrShim *e = br_thunks; e->name; e++) (void)rt64_thunk_of(e->dll, e->name);   /* every method has a shim */
    printf("%d thunks registered\n", g_nth);
    for (int i = 0; i < g_nth; i++) CHECK(g_th[i].fn != NULL);

    /* ---- factory, adapter, output ---- */
    void *fac = NULL;
    CHECK(X("dxgi.dll", "CreateDXGIFactory1", I(&G_IDXGIFactory1_), I(&fac)) == 0 && fac);
    printf("factory presents %s\n", br_debug_iface(fac));
    void *ad = NULL;
    CHECK(M(fac, IDXGIFactory1, EnumAdapters1, I(0), I(&ad)) == 0 && ad);
    uint8_t desc[320]; memset(desc, 0xEE, sizeof desc);
    CHECK(M(ad, IDXGIAdapter1, GetDesc1, I(desc)) == 0);
    const uint16_t *dname = (const uint16_t *)desc;          /* Windows layout: WCHAR Description[128] at 0 */
    uint32_t vendor; memcpy(&vendor, desc + 256, 4);
    uint64_t vram; memcpy(&vram, desc + 272, 8);
    char nm[129]; int i = 0; for (; i < 128 && dname[i]; i++) nm[i] = (char)dname[i]; nm[i] = 0;
    printf("adapter \"%s\" vendor %#x, %llu MB, presents %s\n", nm, vendor, (unsigned long long)(vram >> 20), br_debug_iface(ad));
    CHECK(i > 3 && desc[311] != 0xEE && desc[312] == 0xEE);  /* DESC1 is 312 bytes: nothing written past it */
    void *out = NULL;
    HRESULT ro = (HRESULT)M(ad, IDXGIAdapter, EnumOutputs, I(0), I(&out));
    if (ro == 0) {
        uint8_t od[96]; memset(od, 0, sizeof od);
        CHECK(M(out, IDXGIOutput, GetDesc, I(od)) == 0);
        uint64_t hmon; memcpy(&hmon, od + 88, 8);
        CHECK(hmon == 0x00010001);                           /* user32's monitor handle */
        CHECK(((uint16_t *)od)[0] != 0);                     /* DeviceName in UTF-16 */
        M(out, IUnknown, Release);
    } else printf("  (no outputs: %#x)\n", (unsigned)ro);

    /* ---- device ---- */
    void *dev = NULL, *ctx = NULL; uint32_t fl = 0;
    D3D_FEATURE_LEVEL want = D3D_FEATURE_LEVEL_11_0;
    CHECK(X("d3d11.dll", "D3D11CreateDevice", I(ad), I(D3D_DRIVER_TYPE_UNKNOWN), I(0), I(D3D11_CREATE_DEVICE_DEBUG),
            I(&want), I(1), I(D3D11_SDK_VERSION), I(&dev), I(&fl), I(&ctx)) == 0);
    CHECK(dev && ctx && fl == D3D_FEATURE_LEVEL_11_0);
    printf("device presents %s, context presents %s\n", br_debug_iface(dev), br_debug_iface(ctx));
    /* identity: QueryInterface back to ID3D11Device gives the same pointer; IDXGIDevice -> adapter is ours */
    void *dev2 = NULL, *dxgidev = NULL, *ad2 = NULL;
    CHECK(M(dev, IUnknown, QueryInterface, I(&G_ID3D11Device_), I(&dev2)) == 0 && dev2 == dev);
    CHECK(M(dev, IUnknown, QueryInterface, I(&G_IDXGIDevice_), I(&dxgidev)) == 0 && dxgidev && dxgidev != dev);
    CHECK(M(dxgidev, IDXGIDevice, GetAdapter, I(&ad2)) == 0 && br_debug_iface(ad2) != NULL);
    M(ad2, IUnknown, Release); M(dxgidev, IUnknown, Release); M(dev2, IUnknown, Release);

    /* ---- swap chain on the window (HWND translated to the SDL window) ---- */
    DXGI_SWAP_CHAIN_DESC scd; memset(&scd, 0, sizeof scd);
    scd.BufferDesc.Width = 320; scd.BufferDesc.Height = 180; scd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    scd.SampleDesc.Count = 1; scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; scd.BufferCount = 2;
    scd.OutputWindow = FAKE_HWND; scd.Windowed = FALSE; scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    void *sc = NULL;
    CHECK(M(fac, IDXGIFactory, CreateSwapChain, I(dev), I(&scd), I(&sc)) == 0 && sc);
    printf("swap chain presents %s\n", br_debug_iface(sc));
    DXGI_SWAP_CHAIN_DESC got; memset(&got, 0, sizeof got);
    CHECK(M(sc, IDXGISwapChain, GetDesc, I(&got)) == 0 && got.OutputWindow == FAKE_HWND && got.BufferDesc.Width == 320);
    CHECK(M(sc, IDXGISwapChain, SetFullscreenState, I(TRUE), I(0)) == 0);
    BOOL fs = 0; void *fo = (void *)1;
    CHECK(M(sc, IDXGISwapChain, GetFullscreenState, I(&fs), I(&fo)) == 0 && fs == TRUE && fo == NULL);
    UINT sup = 99;
    CHECK(M(sc, IDXGISwapChain3, CheckColorSpaceSupport, I(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020), I(&sup)) == 0 && sup == 0);
    CHECK(M(sc, IDXGISwapChain3, CheckColorSpaceSupport, I(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709), I(&sup)) == 0 && sup == 1);

    /* ---- back buffer, render target, clear, read back ---- */
    void *bb = NULL, *rtv = NULL;
    CHECK(M(sc, IDXGISwapChain, GetBuffer, I(0), I(&G_ID3D11Texture2D_), I(&bb)) == 0 && bb);
    printf("back buffer presents %s\n", br_debug_iface(bb));
    CHECK(M(dev, ID3D11Device, CreateRenderTargetView, I(bb), I(0), I(&rtv)) == 0 && rtv);
    M(ctx, ID3D11DeviceContext, OMSetRenderTargets, I(1), I(&rtv), I(0));
    void *rtv_out[1] = { 0 }, *dsv_out = (void *)1;
    M(ctx, ID3D11DeviceContext, OMGetRenderTargets, I(1), I(rtv_out), I(&dsv_out));
    CHECK(rtv_out[0] == rtv && dsv_out == NULL);           /* identity through an out array */
    if (rtv_out[0]) M(rtv_out[0], IUnknown, Release);
    float color[4] = { 0.25f, 0.5f, 0.75f, 1.0f };
    M(ctx, ID3D11DeviceContext, ClearRenderTargetView, I(rtv), I(color));
    D3D11_TEXTURE2D_DESC td; memset(&td, 0, sizeof td);
    td.Width = 320; td.Height = 180; td.MipLevels = 1; td.ArraySize = 1; td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_STAGING; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    void *stg = NULL;
    CHECK(M(dev, ID3D11Device, CreateTexture2D, I(&td), I(0), I(&stg)) == 0 && stg);
    M(ctx, ID3D11DeviceContext, CopyResource, I(stg), I(bb));
    D3D11_MAPPED_SUBRESOURCE ms; memset(&ms, 0, sizeof ms);
    CHECK(M(ctx, ID3D11DeviceContext, Map, I(stg), I(0), I(D3D11_MAP_READ), I(0), I(&ms)) == 0 && ms.pData);
    if (ms.pData) {
        const uint8_t *px = (const uint8_t *)ms.pData + 90 * ms.RowPitch + 160 * 4;
        printf("pixel (160,90) = %u %u %u %u\n", px[0], px[1], px[2], px[3]);
        CHECK(abs(px[0] - 64) <= 1 && abs(px[1] - 128) <= 1 && abs(px[2] - 191) <= 1 && px[3] == 255);
        M(ctx, ID3D11DeviceContext, Unmap, I(stg), I(0));
    }
    /* ---- float in xmm3 and an integer on the stack: ClearDepthStencilView(dsv, flags, 0.25f, 7) ---- */
    td.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT; td.Usage = D3D11_USAGE_DEFAULT; td.CPUAccessFlags = 0;
    td.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    void *dtex = NULL, *dsv = NULL, *dstg = NULL;
    CHECK(M(dev, ID3D11Device, CreateTexture2D, I(&td), I(0), I(&dtex)) == 0 && dtex);
    CHECK(M(dev, ID3D11Device, CreateDepthStencilView, I(dtex), I(0), I(&dsv)) == 0 && dsv);
    M(ctx, ID3D11DeviceContext, ClearDepthStencilView, I(dsv), I(D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL), F(0.25f), I(7));
    td.Usage = D3D11_USAGE_STAGING; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ; td.BindFlags = 0;
    CHECK(M(dev, ID3D11Device, CreateTexture2D, I(&td), I(0), I(&dstg)) == 0 && dstg);
    M(ctx, ID3D11DeviceContext, CopyResource, I(dstg), I(dtex));
    memset(&ms, 0, sizeof ms);
    CHECK(M(ctx, ID3D11DeviceContext, Map, I(dstg), I(0), I(D3D11_MAP_READ), I(0), I(&ms)) == 0 && ms.pData);
    if (ms.pData) {
        float d; memcpy(&d, (const uint8_t *)ms.pData + 10 * ms.RowPitch + 10 * 8, 4);
        uint8_t st = ((const uint8_t *)ms.pData)[10 * ms.RowPitch + 10 * 8 + 4];
        printf("depth %.4f stencil %u\n", d, st);
        CHECK(fabsf(d - 0.25f) < 1e-6f && st == 7);
        M(ctx, ID3D11DeviceContext, Unmap, I(dstg), I(0));
    }
    /* ---- float return (xmm0): dxvk doesn't implement min LOD and returns 0 ---- */
    { float fr = 1.0f; Arg a[] = { I(ctx), I(bb) };
      int k = BRI_ID3D11DeviceContext, slot = -1;
      for (int s = 0; s < br_ifaces[k].nslots; s++) if (!strcmp(br_slots[k][s], "ID3D11DeviceContext_GetResourceMinLOD")) slot = s;
      gcall_va(((uint64_t *)(uintptr_t)*(uint64_t *)ctx)[slot], 2, a, &fr);
      CHECK(fr == 0.0f); }
    /* ---- a game-owned object stored as private data ---- */
    g_guest_vt[0] = 0x14000a000; g_guest_vt[1] = 0x14000a010; g_guest_vt[2] = 0x14000a020;
    struct { uint64_t vtbl; } guest_obj = { (uint64_t)(uintptr_t)g_guest_vt };
    CHECK(M(bb, ID3D11DeviceChild, SetPrivateDataInterface, I(&G_priv), I(&guest_obj)) == 0);
    CHECK(g_guest_refs == 2);                                /* dxvk AddRef'd it through the proxy */
    void *back = NULL; UINT sz = 8;
    CHECK(M(bb, ID3D11DeviceChild, GetPrivateData, I(&G_priv), I(&sz), I(&back)) == 0 && back == &guest_obj && g_guest_refs == 3);
    CHECK(M(bb, ID3D11DeviceChild, SetPrivateDataInterface, I(&G_priv), I(0)) == 0 && g_guest_refs == 2);

    /* ---- present ---- */
    CHECK(M(sc, IDXGISwapChain, Present, I(0), I(0)) == 0);
    CHECK(M(sc, IDXGISwapChain, Present, I(0), I(0)) == 0);

    /* ---- release: Release returning 0 frees the wrappers ---- */
    CHECK(M(dstg, IUnknown, Release) == 0 && br_debug_iface(dstg) == NULL);
    M(dsv, IUnknown, Release); M(dtex, IUnknown, Release); M(stg, IUnknown, Release);
    M(rtv, IUnknown, Release); M(bb, IUnknown, Release);
    M(sc, IUnknown, Release); M(ctx, IUnknown, Release);
    printf("device Release -> %llu\n", (unsigned long long)M(dev, IUnknown, Release));
    M(ad, IUnknown, Release); M(fac, IUnknown, Release);

    printf(fails ? "%d of %d checks FAILED\n" : "all %d checks passed\n", fails ? fails : checks, checks);
    SDL_DestroyWindow(g_win); SDL_Quit();
    return fails != 0;
}
