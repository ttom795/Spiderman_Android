/* Host test of the window / input layer (user32.c, rawinput.c, xinput.c)
 * without the core: "guest" window procedures are host functions (the test's
 * rt64_call_guest calls the VA as a host pointer), and the backend is a fake
 * one defined here that replays scripted events and pad states.
 * Run: sh runtime/win64/test/user32_test.sh */
#include "win64_shim.h"
#include "user32.h"
#include "user32_be.h"
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

static int checks, fails;
#define CHECK(c) do { checks++; if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

/* ---- what the core would provide ---- */
void w64_log(const char *f, ...) { if (getenv("U32_TEST_LOG")) { va_list a; va_start(a, f); vprintf(f, a); va_end(a); putchar('\n'); } }
static DWORD g_last_error;
void w64_set_last_error(DWORD e) { g_last_error = e; }
const char *rt64_save_dir = "/tmp/user32_test_save";
uint64_t rt64_call_guest(uint64_t va, int nargs, const uint64_t *a) {
    typedef uint64_t (*F4)(uint64_t, uint64_t, uint64_t, uint64_t);
    (void)nargs;
    return ((F4)(uintptr_t)va)(a[0], a[1], a[2], a[3]);
}

/* ---- fake backend ---- */
static U32Event g_ev[64]; static int g_nev, g_iev;
static uint32_t g_ms = 1000;
static int g_pad_present[4]; static int g_pad_ax[4][6]; static int g_pad_keys[4][320];
static void *g_bewin; static int g_be_shown;
static void ev(U32Event e) { g_ev[g_nev++] = e; }
void be_init(void) {}
int be_poll(U32Event *e) { if (g_iev < g_nev) { *e = g_ev[g_iev++]; return 1; } return 0; }
void *be_window_create(int w, int h, const char *t) { (void)w; (void)h; (void)t; g_bewin = (void *)(uintptr_t)0xBE000; return g_bewin; }
void be_window_destroy(void *w) { (void)w; g_bewin = NULL; }
void be_window_show(void *w, int s) { (void)w; g_be_shown = s; }
void be_window_title(void *w, const char *t) { (void)w; (void)t; }
void be_set_client_size(int w, int h) { (void)w; (void)h; }
uint32_t be_ticks_ms(void) { return g_ms; }
int be_pad_present(int i) { return g_pad_present[i]; }
void be_pad_axes(int i, int ax[6]) { memcpy(ax, g_pad_ax[i], sizeof g_pad_ax[i]); }
int be_pad_key(int i, int kc) { return kc > 0 && kc < 320 ? g_pad_keys[i][kc] : 0; }
static int g_rumble_lo;
void be_pad_rumble(int i, uint16_t lo, uint16_t hi) { (void)i; (void)hi; g_rumble_lo = lo; }
void be_message_box(const char *t, const char *x) { (void)t; (void)x; }

/* ---- the shims under test ---- */
typedef uint32_t UINT; typedef uint64_t WPARAM; typedef int64_t LPARAM; typedef int64_t LRESULT;
typedef struct { int32_t left, top, right, bottom; } RECT;
uint16_t w64_RegisterClassExW(const uint8_t *wc);
HWND w64_CreateWindowExW(DWORD, LPCWSTR, LPCWSTR, DWORD, int, int, int, int, HWND, uint64_t, uint64_t, uint64_t);
BOOL w64_ShowWindow(HWND, int);
BOOL w64_DestroyWindow(HWND);
BOOL w64_GetClientRect(HWND, RECT *);
BOOL w64_SetWindowPos(HWND, HWND, int, int, int, int, UINT);
BOOL w64_PeekMessageW(uint8_t *, HWND, UINT, UINT, UINT);
BOOL w64_GetMessageW(uint8_t *, HWND, UINT, UINT);
BOOL w64_TranslateMessage(const uint8_t *);
LRESULT w64_DispatchMessageW(const uint8_t *);
BOOL w64_PostMessageW(HWND, UINT, WPARAM, LPARAM);
void w64_PostQuitMessage(int);
LRESULT w64_SendMessageW(HWND, UINT, WPARAM, LPARAM);
uint64_t w64_SetTimer(HWND, uint64_t, UINT, uint64_t);
BOOL w64_KillTimer(HWND, uint64_t);
int w64_GetSystemMetrics(int);
uint64_t w64_MonitorFromWindow(HWND, DWORD);
BOOL w64_GetMonitorInfoW(uint64_t, uint8_t *);
BOOL w64_EnumDisplaySettingsW(LPCWSTR, DWORD, uint8_t *);
int16_t w64_GetAsyncKeyState(int);
UINT w64_MapVirtualKeyW(UINT, UINT);
int w64_GetKeyNameTextW(LONG, WCHAR *, int);
int64_t w64_GetWindowLongPtrW(HWND, int);
int64_t w64_SetWindowLongPtrW(HWND, int, int64_t);
int w64_MessageBoxW(HWND, LPCWSTR, LPCWSTR, UINT);
BOOL w64_RegisterRawInputDevices(const uint8_t *, uint32_t, uint32_t);
uint32_t w64_GetRawInputData(uint64_t, uint32_t, uint8_t *, uint32_t *, uint32_t);
DWORD w64_XInputGetState(DWORD, uint8_t *);
DWORD w64_XInputSetState(DWORD, uint8_t *);
DWORD w64_XInputGetCapabilities(DWORD, DWORD, uint8_t *);

/* ---- a "guest" window procedure that records what it gets ---- */
#define MAXLOG 256
static struct { uint64_t h; UINT m; WPARAM wp; LPARAM lp; } g_log[MAXLOG]; static int g_nlog;
static int g_create_refuse;
static uint64_t wndproc(uint64_t h, uint64_t m, uint64_t wp, uint64_t lp) {
    if (g_nlog < MAXLOG) { g_log[g_nlog].h = h; g_log[g_nlog].m = (UINT)m; g_log[g_nlog].wp = wp; g_log[g_nlog].lp = (LPARAM)lp; g_nlog++; }
    if (m == 0x0081) return 1;                               /* WM_NCCREATE */
    if (m == 0x0001) return g_create_refuse ? (uint64_t)-1 : 0;   /* WM_CREATE */
    if (m == 0x0400) return wp + lp;                          /* WM_USER: echo */
    return 0;
}
static int seen(UINT m) { for (int i = 0; i < g_nlog; i++) if (g_log[i].m == m) return i + 1; return 0; }
static int count(UINT m) { int n = 0; for (int i = 0; i < g_nlog; i++) n += g_log[i].m == m; return n; }
static int g_timer_calls;
static uint64_t timerproc(uint64_t h, uint64_t m, uint64_t id, uint64_t t) { (void)h; (void)m; (void)id; (void)t; g_timer_calls++; return 0; }

static void wstr(WCHAR *d, const char *s) { while ((*d++ = (unsigned char)*s++)) {} }
/* drain the queue, dispatching like the game's loop; returns messages handled */
static int pump_all(void) {
    uint8_t msg[48]; int n = 0;
    while (w64_PeekMessageW(msg, NULL, 0, 0, 1)) { w64_TranslateMessage(msg); w64_DispatchMessageW(msg); n++; if (n > 500) break; }
    return n;
}

int main(void) {
    setenv("LB_RENDER_SIZE", "960x432", 1);

    /* metrics / monitors follow the render size */
    CHECK(w64_GetSystemMetrics(0) == 960 && w64_GetSystemMetrics(1) == 432 && w64_GetSystemMetrics(80) == 1);
    uint8_t mi[104] = {0}; *(uint32_t *)mi = 104;
    CHECK(w64_GetMonitorInfoW(w64_MonitorFromWindow(NULL, 2), mi) && ((RECT *)(mi + 4))->right == 960 && *(uint32_t *)(mi + 36) == 1);
    uint8_t dm[220] = {0}; *(uint16_t *)(dm + 68) = 220;
    CHECK(w64_EnumDisplaySettingsW(NULL, (DWORD)-1, dm) && *(uint32_t *)(dm + 172) == 960 && *(uint32_t *)(dm + 176) == 432);
    CHECK(!w64_EnumDisplaySettingsW(NULL, 1, dm));

    /* class + window: NCCREATE, CREATE, SIZE, MOVE, then show -> activation */
    WCHAR cls[32], title[32]; wstr(cls, "SpiderManWnd"); wstr(title, "Marvel's Spider-Man");
    uint8_t wc[80] = {0}; *(uint32_t *)wc = 80; *(uint64_t *)(wc + 8) = (uint64_t)(uintptr_t)wndproc;
    *(int32_t *)(wc + 20) = 16; *(uint64_t *)(wc + 64) = (uint64_t)(uintptr_t)cls;
    uint16_t atom = w64_RegisterClassExW(wc);
    CHECK(atom != 0);
    CHECK(w64_RegisterClassExW(wc) == 0 && g_last_error == 1410);
    HWND h = w64_CreateWindowExW(0, cls, title, 0x00CF0000u /* WS_OVERLAPPEDWINDOW */, (int)0x80000000, 0, 960, 432, NULL, 0, 0x140000000ull, 0);
    CHECK(h != NULL);
    CHECK(seen(0x0081) && seen(0x0001) && seen(0x0081) < seen(0x0001));   /* NCCREATE before CREATE */
    CHECK(seen(0x0005) && seen(0x0003));                                   /* WM_SIZE, WM_MOVE */
    { int i = seen(0x0005) - 1; CHECK(g_log[i].lp == (960 | 432 << 16)); }
    { int i = seen(0x0001) - 1; uint8_t *cs = (uint8_t *)(uintptr_t)g_log[i].lp;
      CHECK(*(int32_t *)(cs + 36) == 960 && *(int32_t *)(cs + 32) == 432 && *(uint64_t *)(cs + 64) == (uint64_t)(uintptr_t)cls); }
    CHECK(u32_main_window() == NULL);                                      /* not shown yet */
    g_nlog = 0;
    w64_ShowWindow(h, 5);
    CHECK(u32_main_window() == h && g_be_shown == 1 && u32_backend_window(h) == g_bewin);
    CHECK(seen(0x0018) && seen(0x001C) && seen(0x0006) && seen(0x0007));  /* SHOWWINDOW, ACTIVATEAPP, ACTIVATE, SETFOCUS */
    RECT r; CHECK(w64_GetClientRect(h, &r) && r.right == 960 && r.bottom == 432);
    int cw, ch; CHECK(u32_client_size(h, &cw, &ch) && cw == 960 && ch == 432);
    CHECK(w64_SetWindowLongPtrW(h, -21, 0x1234) == 0 && w64_GetWindowLongPtrW(h, -21) == 0x1234);   /* GWLP_USERDATA */
    CHECK(w64_SetWindowLongPtrW(h, 8, 0x55) == 0 && w64_GetWindowLongPtrW(h, 8) == 0x55);          /* window extra bytes */
    CHECK(w64_GetWindowLongPtrW(h, 9) == 0 && g_last_error == 1413);                               /* past the extra bytes */

    /* SendMessage is direct; PostMessage goes through the queue */
    CHECK(w64_SendMessageW(h, 0x0400, 40, 2) == 42);
    g_nlog = 0;
    CHECK(w64_PostMessageW(h, 0x0401, 7, 8));
    CHECK(count(0x0401) == 0);
    CHECK(pump_all() == 1 && count(0x0401) == 1);

    /* keyboard: SDL scancode 4 = 'A' -> WM_KEYDOWN 'A', TranslateMessage -> WM_CHAR 'a', WM_KEYUP; async state */
    g_nlog = 0;
    ev((U32Event){ .type = UE_KEY, .down = 1, .hid = 4 });
    pump_all();
    CHECK(seen(0x0100) && g_log[seen(0x0100) - 1].wp == 'A' && ((g_log[seen(0x0100) - 1].lp >> 16) & 0xFF) == 0x1E);
    CHECK(seen(0x0102) && g_log[seen(0x0102) - 1].wp == 'a');
    CHECK(w64_GetAsyncKeyState('A') & 0x8000);
    ev((U32Event){ .type = UE_KEY, .down = 0, .hid = 4 });
    pump_all();
    CHECK(seen(0x0101) && !(w64_GetAsyncKeyState('A') & 0x8000));
    /* Alt+F4 style system key: Alt down -> WM_SYSKEYDOWN */
    g_nlog = 0;
    ev((U32Event){ .type = UE_KEY, .down = 1, .hid = 226 }); ev((U32Event){ .type = UE_KEY, .down = 0, .hid = 226 });
    pump_all();
    CHECK(seen(0x0104) && seen(0x0105));
    /* key names and scan codes */
    WCHAR nm[32]; CHECK(w64_GetKeyNameTextW(0x1E << 16, nm, 32) == 1 && nm[0] == 'A');
    CHECK(w64_GetKeyNameTextW(0x39 << 16, nm, 32) == 5 && nm[0] == 'S');      /* Space */
    CHECK(w64_MapVirtualKeyW('W', 0) == 0x11 && w64_MapVirtualKeyW(0x11, 1) == 'W');
    CHECK(w64_MapVirtualKeyW(0x25, 4) == 0xE04B);                            /* Left: extended */

    /* mouse: legacy messages, then raw input with RIDEV_NOLEGACY */
    g_nlog = 0;
    ev((U32Event){ .type = UE_MOUSEMOVE, .x = 100, .y = 50, .dx = 3, .dy = -2 });
    ev((U32Event){ .type = UE_MOUSEBTN, .down = 1, .button = 1, .x = 100, .y = 50 });
    pump_all();
    CHECK(seen(0x0200) && g_log[seen(0x0200) - 1].lp == (100 | 50 << 16));
    CHECK(seen(0x0201) && (g_log[seen(0x0201) - 1].wp & 1));
    ev((U32Event){ .type = UE_MOUSEBTN, .down = 0, .button = 1, .x = 100, .y = 50 }); pump_all();
    uint8_t rid[16] = {0}; *(uint16_t *)rid = 1; *(uint16_t *)(rid + 2) = 2; *(uint32_t *)(rid + 4) = 0x30;   /* mouse, NOLEGACY */
    *(uint64_t *)(rid + 8) = (uint64_t)(uintptr_t)h;
    CHECK(w64_RegisterRawInputDevices(rid, 1, 16));
    g_nlog = 0;
    ev((U32Event){ .type = UE_MOUSEMOVE, .x = 110, .y = 40, .dx = 10, .dy = -10 });
    pump_all();
    CHECK(seen(0x00FF) && !seen(0x0200));                                    /* WM_INPUT only */
    { uint64_t hr = (uint64_t)g_log[seen(0x00FF) - 1].lp; uint32_t cb = 0;
      CHECK(w64_GetRawInputData(hr, 0x10000003, NULL, &cb, 24) == 0 && cb == 48);
      uint8_t buf[48]; CHECK(w64_GetRawInputData(hr, 0x10000003, buf, &cb, 24) == 48);
      CHECK(*(uint32_t *)buf == 0 && *(int32_t *)(buf + 24 + 12) == 10 && *(int32_t *)(buf + 24 + 16) == -10); }

    /* timers: WM_TIMER for a window timer, TIMERPROC called through DispatchMessage */
    g_nlog = 0;
    CHECK(w64_SetTimer(h, 5, 10, 0) == 5);
    uint64_t tid = w64_SetTimer(NULL, 0, 10, (uint64_t)(uintptr_t)timerproc);
    CHECK(tid != 0);
    g_ms += 20; pump_all();
    CHECK(count(0x0113) == 1 && g_log[seen(0x0113) - 1].wp == 5 && g_timer_calls == 1);
    CHECK(w64_KillTimer(h, 5) && w64_KillTimer(NULL, tid));
    g_ms += 20; g_nlog = 0; pump_all();
    CHECK(count(0x0113) == 0);

    /* focus loss releases held keys (Android pause) */
    ev((U32Event){ .type = UE_KEY, .down = 1, .hid = 22 }); pump_all();     /* 'S' */
    CHECK(w64_GetAsyncKeyState('S') & 0x8000);
    g_nlog = 0;
    u32_app_active(0); pump_all();
    CHECK(!(w64_GetAsyncKeyState('S') & 0x8000) && seen(0x001C) && g_log[seen(0x001C) - 1].wp == 0);
    u32_app_active(1); pump_all();

    /* XInput: pad 0 always there; raw Android pad events; A/B and X/Y swapped on physical pads */
    uint8_t st[16];
    CHECK(w64_XInputGetState(0, st) == 0 && *(uint16_t *)(st + 4) == 0);
    CHECK(w64_XInputGetState(1, st) == 1167);
    uint32_t pk0 = *(uint32_t *)st;
    u32_pad_raw_key(97, 1);                    /* physical B (Android KEYCODE_BUTTON_B) */
    u32_pad_raw_axes(0, -1.0f, 0, 0, 0, 0.8f); /* left stick up, right trigger */
    CHECK(w64_XInputGetState(0, st) == 0 && *(uint16_t *)(st + 4) == 0x1000 && *(int16_t *)(st + 10) >= 32766 && st[7] == 204);
    CHECK(*(uint32_t *)st != pk0);
    u32_pad_raw_key(-1, 0);
    CHECK(w64_XInputGetState(0, st) == 0 && *(uint16_t *)(st + 4) == 0 && st[7] == 0);
    g_pad_present[1] = 1;
    g_pad_ax[1][1] = -32768;                   /* left stick pushed up (SDL: negative = up) */
    CHECK(w64_XInputGetState(1, st) == 0 && *(int16_t *)(st + 10) == 32767);     /* XInput: up is positive */
    static const struct { int key; uint16_t bit; } FACE[] = { { 96, 0x2000 }, { 97, 0x1000 }, { 99, 0x8000 }, { 100, 0x4000 }, { 102, 0x100 }, { 19, 0x1 } };
    for (unsigned i = 0; i < sizeof FACE / sizeof FACE[0]; i++) {
        g_pad_keys[1][FACE[i].key] = 1;
        CHECK(w64_XInputGetState(1, st) == 0 && *(uint16_t *)(st + 4) == FACE[i].bit);
        g_pad_keys[1][FACE[i].key] = 0;
    }
    uint8_t vib[4] = { 0x34, 0x12, 0, 0 };
    CHECK(w64_XInputSetState(1, vib) == 0 && g_rumble_lo == 0x1234);
    uint8_t caps[20]; CHECK(w64_XInputGetCapabilities(0, 0, caps) == 0 && caps[0] == 1);

    /* window properties, text, enumeration */
    BOOL w64_SetPropA(HWND, LPCSTR, uint64_t); uint64_t w64_GetPropA(HWND, LPCSTR);
    BOOL w64_SetWindowTextW(HWND, LPCWSTR); int w64_GetWindowTextA(HWND, char *, int); BOOL w64_EnumWindows(uint64_t, int64_t);
    CHECK(w64_SetPropA(h, "Game", 0xABCDEF) && w64_GetPropA(h, "game") == 0xABCDEF && w64_GetPropA(h, "Other") == 0);
    CHECK(w64_SetPropA(h, "Game", 7) && w64_GetPropA(h, "Game") == 7);
    WCHAR t3[16]; wstr(t3, "Spidey"); char tb[32];
    CHECK(w64_SetWindowTextW(h, t3) && w64_GetWindowTextA(h, tb, sizeof tb) == 6 && !strcmp(tb, "Spidey"));
    g_nlog = 0;
    CHECK(w64_EnumWindows((uint64_t)(uintptr_t)wndproc, 0x99) && g_nlog == 1 && g_log[0].h == (uint64_t)(uintptr_t)h && g_log[0].m == 0x99);

    /* message boxes don't block */
    WCHAR t1[16], t2[16]; wstr(t1, "text"); wstr(t2, "cap");
    CHECK(w64_MessageBoxW(h, t1, t2, 4 /* MB_YESNO */) == 6);

    /* close: WM_CLOSE -> DefWindowProc would destroy; the game's proc returns 0, so post quit ourselves */
    w64_PostQuitMessage(3);
    uint8_t msg[48];
    CHECK(w64_GetMessageW(msg, NULL, 0, 0) == FALSE && *(uint32_t *)(msg + 8) == 0x0012 && *(uint64_t *)(msg + 16) == 3);
    g_nlog = 0;
    CHECK(w64_DestroyWindow(h) && seen(0x0002) && seen(0x0082) && !u32_is_window(h) && u32_main_window() == NULL);

    /* a refused WM_CREATE fails creation */
    g_create_refuse = 1;
    CHECK(w64_CreateWindowExW(0, cls, title, 0, 0, 0, 10, 10, NULL, 0, 0, 0) == NULL);
    g_create_refuse = 0;

    printf("%d checks, %d failed\n", checks, fails);
    return fails != 0;
}
