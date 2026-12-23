/* USER32 / GDI32 for the 64-bit runtime: windows, window classes, message
 * queues, window procedures (guest code, called with rt64_call_guest), timers,
 * monitors and display settings, keyboard state and key names, cursor, GDI
 * device contexts. Input arrives from the backend (user32_sdl.c, or the
 * headless stand-in) when the window's thread pumps messages. See user32.h.
 *
 * Model:
 *   - HWNDs are runtime handles (0x10010, 0x10020, ...). The first top-level
 *     window that is shown, or that DXGI asks for (u32_backend_window), gets
 *     the one backend window; helpers and message-only windows never do.
 *   - No frames: window rect = client rect = the size the game asked for
 *     (AdjustWindowRect adds nothing), positioned at (0,0) on a single monitor
 *     whose size is the render size (LB_RENDER_SIZE).
 *   - One message queue per thread. Posted messages and input go through the
 *     queue; "sent" messages (WM_CREATE, WM_SIZE, WM_ACTIVATE...) call the
 *     window procedure directly, as Windows does for same-thread SendMessage
 *     and for sent messages delivered inside PeekMessage/GetMessage.
 *   - Backend events are pumped by the thread that owns the main window,
 *     inside PeekMessage / GetMessage / WaitMessage.
 * Struct layouts are x64 (MSG 48, WNDCLASSEXW 80, CREATESTRUCTW 80, RECT 16,
 * MONITORINFOEXW 104, DEVMODEW 220, DISPLAY_DEVICEW 840, WINDOWINFO 60). */
#include "win64_shim.h"
#include "user32.h"
#include "user32_be.h"
#include "user32_int.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <pthread.h>
#include <time.h>
#include <errno.h>

/* core interface (rt64.h); weak so the window layer also links in its host test without the core */
#include "rt64.h"
RtThread *rt64_thread_current(void) __attribute__((weak));
void rt64_register_shims(const W64Shim *table, int prio) __attribute__((weak));
#define LOWORD_(x) ((uint32_t)(x) & 0xFFFFu)

typedef uint32_t UINT; typedef uint64_t WPARAM; typedef int64_t LPARAM; typedef int64_t LRESULT;
typedef struct { int32_t left, top, right, bottom; } RECT;
typedef struct { int32_t x, y; } POINT;

#define WM_NULL 0x0000
#define WM_CREATE 0x0001
#define WM_DESTROY 0x0002
#define WM_MOVE 0x0003
#define WM_SIZE 0x0005
#define WM_ACTIVATE 0x0006
#define WM_SETFOCUS 0x0007
#define WM_KILLFOCUS 0x0008
#define WM_PAINT 0x000F
#define WM_CLOSE 0x0010
#define WM_QUIT 0x0012
#define WM_ERASEBKGND 0x0014
#define WM_SHOWWINDOW 0x0018
#define WM_ACTIVATEAPP 0x001C
#define WM_SETCURSOR 0x0020
#define WM_GETMINMAXINFO 0x0024
#define WM_NCCREATE 0x0081
#define WM_NCDESTROY 0x0082
#define WM_NCCALCSIZE 0x0083
#define WM_NCHITTEST 0x0084
#define WM_NCACTIVATE 0x0086
#define WM_INPUT 0x00FF
#define WM_KEYDOWN 0x0100
#define WM_KEYUP 0x0101
#define WM_CHAR 0x0102
#define WM_SYSKEYDOWN 0x0104
#define WM_SYSKEYUP 0x0105
#define WM_SYSCHAR 0x0106
#define WM_SYSCOMMAND 0x0112
#define WM_TIMER 0x0113
#define WM_MOUSEMOVE 0x0200
#define WM_LBUTTONDOWN 0x0201
#define WM_LBUTTONUP 0x0202
#define WM_RBUTTONDOWN 0x0204
#define WM_RBUTTONUP 0x0205
#define WM_MBUTTONDOWN 0x0207
#define WM_MBUTTONUP 0x0208
#define WM_MOUSEWHEEL 0x020A
#define WM_XBUTTONDOWN 0x020B
#define WM_XBUTTONUP 0x020C
#define WM_MOUSEHWHEEL 0x020E
#define WM_USER 0x0400
#define SC_CLOSE 0xF060
#define WS_CHILD   0x40000000u
#define WS_VISIBLE 0x10000000u
#define SW_HIDE 0
#define SW_MINIMIZE 6
#define SIZE_RESTORED 0
#define WA_INACTIVE 0
#define WA_ACTIVE 1
#define HWND_MESSAGE_ ((uint64_t)-3)
#define CW_USEDEFAULT_ ((int32_t)0x80000000)
#define PM_REMOVE 1u
#define SWP_NOSIZE 0x1u
#define SWP_NOMOVE 0x2u
#define SWP_SHOWWINDOW 0x40u
#define SWP_HIDEWINDOW 0x80u
#define ERROR_INVALID_WINDOW_HANDLE 1400u
#define ERROR_CLASS_ALREADY_EXISTS 1410u
#define ERROR_CANNOT_FIND_WND_CLASS 1407u

/* ------------------------------------------------------------- helpers */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_scr_w = 1066, g_scr_h = 480;
static int g_screen_known;

void u32_screen_size(int *w, int *h) {
    if (!g_screen_known) {
        g_screen_known = 1;
        const char *rs = getenv("LB_RENDER_SIZE"); int a, b;
        if (rs && sscanf(rs, "%dx%d", &a, &b) == 2 && a > 0 && b > 0) { g_scr_w = a; g_scr_h = b; }
    }
    if (w) *w = g_scr_w;
    if (h) *h = g_scr_h;
}
static uint32_t cur_tid(void) {
    /* the guest thread id when the core is linked (the test harness has one thread: 1) */
    if (rt64_thread_current) { RtThread *t = rt64_thread_current(); if (t) return t->tid; }
    return 1;
}
static void w2u8(const WCHAR *w, char *out, size_t n) {
    size_t k = 0;
    if ((uintptr_t)w < 0x10000) { snprintf(out, n, "#%u", (unsigned)(uintptr_t)w); return; }
    for (; *w && k + 4 < n; w++) {
        unsigned c = *w;
        if (c < 0x80) out[k++] = (char)c;
        else if (c < 0x800) { out[k++] = (char)(0xC0 | c >> 6); out[k++] = (char)(0x80 | (c & 63)); }
        else { out[k++] = (char)(0xE0 | c >> 12); out[k++] = (char)(0x80 | (c >> 6 & 63)); out[k++] = (char)(0x80 | (c & 63)); }
    }
    out[k] = 0;
}
static int wcs_ieq(const WCHAR *a, const WCHAR *b) {
    for (;; a++, b++) {
        WCHAR x = *a, y = *b;
        if (x >= 'A' && x <= 'Z') x += 32;
        if (y >= 'A' && y <= 'Z') y += 32;
        if (x != y) return 0;
        if (!x) return 1;
    }
}
static void wcopy(WCHAR *d, const WCHAR *s, size_t n) {
    size_t i = 0; if ((uintptr_t)s >= 0x10000) for (; s[i] && i + 1 < n; i++) d[i] = s[i];
    d[i] = 0;
}
static void a2w(const char *s, WCHAR *d, size_t n) { size_t i = 0; for (; s[i] && i + 1 < n; i++) d[i] = (unsigned char)s[i]; d[i] = 0; }
static uint64_t guest_call4(uint64_t fn, uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
    uint64_t args[4] = { a, b, c, d };
    return rt64_call_guest(fn, 4, args);
}

/* ------------------------------------------------------------- classes */
typedef struct { uint16_t atom; WCHAR name[80]; uint64_t proc, hinst, cursor, icon, bg; int cls_extra, wnd_extra; uint32_t style; } Cls;
static Cls g_cls[64]; static int g_ncls;
static uint16_t g_next_atom = 0xC100;

static Cls *cls_find(const WCHAR *name) {
    for (int i = 0; i < g_ncls; i++) {
        if ((uintptr_t)name < 0x10000) { if (g_cls[i].atom == (uint16_t)(uintptr_t)name) return &g_cls[i]; }
        else if (wcs_ieq(g_cls[i].name, name)) return &g_cls[i];
    }
    return NULL;
}
uint16_t w64_RegisterClassExW(const uint8_t *wc) {
    if (!wc) { w64_set_last_error(87); return 0; }
    uint32_t cb, style; uint64_t proc, hinst, icon, cursor, bg, name; int32_t ce, we;
    memcpy(&cb, wc, 4); memcpy(&style, wc + 4, 4); memcpy(&proc, wc + 8, 8); memcpy(&ce, wc + 16, 4); memcpy(&we, wc + 20, 4);
    memcpy(&hinst, wc + 24, 8); memcpy(&icon, wc + 32, 8); memcpy(&cursor, wc + 40, 8); memcpy(&bg, wc + 48, 8); memcpy(&name, wc + 64, 8);
    pthread_mutex_lock(&g_lock);
    const WCHAR *nm = (const WCHAR *)(uintptr_t)name;
    if (cls_find(nm)) { pthread_mutex_unlock(&g_lock); w64_set_last_error(ERROR_CLASS_ALREADY_EXISTS); return 0; }
    if (g_ncls == 64) { pthread_mutex_unlock(&g_lock); w64_set_last_error(8); return 0; }
    Cls *c = &g_cls[g_ncls++]; memset(c, 0, sizeof *c);
    c->atom = g_next_atom++; wcopy(c->name, nm, 80);
    c->proc = proc; c->hinst = hinst; c->cursor = cursor; c->icon = icon; c->bg = bg; c->cls_extra = ce; c->wnd_extra = we; c->style = style;
    uint16_t a = c->atom;
    pthread_mutex_unlock(&g_lock);
    char n8[160]; w2u8(nm, n8, sizeof n8);
    w64_log("user32: RegisterClassExW \"%s\" proc %#llx -> atom %#x", n8, (unsigned long long)proc, a);
    return a;
}

/* ------------------------------------------------------------- windows */
typedef struct {
    uint64_t h; int alive;
    uint64_t proc, user, hinst, id, parent;
    uint32_t style, exstyle;
    int x, y, w, h_;
    int visible, iconic;
    uint32_t tid;
    void *be;                 /* backend window (main window only) */
    uint16_t atom;
    uint8_t extra[256]; int nextra;
    char title[128];
    struct { char name[48]; uint64_t val; } prop[8]; int nprop;
} Wnd;
static Wnd g_wnd[64]; static int g_nwnd;
static uint64_t g_next_hwnd = 0x10010;
static uint64_t g_main, g_focus, g_active;
static int g_be_taken;        /* the backend window belongs to g_main */

static Wnd *wnd_find(uint64_t h) {
    if (!h) return NULL;
    for (int i = 0; i < g_nwnd; i++) if (g_wnd[i].alive && g_wnd[i].h == h) return &g_wnd[i];
    return NULL;
}
static Wnd *wnd_get(HWND h) { pthread_mutex_lock(&g_lock); Wnd *w = wnd_find((uint64_t)(uintptr_t)h); pthread_mutex_unlock(&g_lock); return w; }
int u32_is_window(HWND h) { return wnd_get(h) != NULL; }
HWND u32_main_window(void) { return (HWND)(uintptr_t)g_main; }
int u32_client_size(HWND h, int *w, int *hh) {
    Wnd *x = wnd_get(h); if (!x) return 0;
    if (w) *w = x->w;
    if (hh) *hh = x->h_;
    return 1;
}
static int top_level(const Wnd *w) { return !(w->style & WS_CHILD) && w->parent != HWND_MESSAGE_ && !w->parent; }
/* the backend window goes to the first top-level window that needs one */
static void *ensure_backend(Wnd *w) {
    if (w->be) return w->be;
    if (!top_level(w)) return NULL;
    pthread_mutex_lock(&g_lock);
    int take = !g_be_taken; if (take) { g_be_taken = 1; g_main = w->h; }
    pthread_mutex_unlock(&g_lock);
    if (!take) return NULL;
    be_init();
    be_set_client_size(w->w, w->h_);
    w->be = be_window_create(w->w, w->h_, w->title);
    w64_log("user32: main window %#llx (%dx%d) backend window %p", (unsigned long long)w->h, w->w, w->h_, w->be);
    return w->be;
}
void *u32_backend_window(HWND h) { Wnd *w = wnd_get(h); return w ? ensure_backend(w) : NULL; }

static LRESULT def_proc(uint64_t h, UINT msg, WPARAM wp, LPARAM lp);
static LRESULT call_proc(uint64_t proc, uint64_t h, UINT msg, WPARAM wp, LPARAM lp) {
    if (!proc) return def_proc(h, msg, wp, lp);
    return (LRESULT)guest_call4(proc, h, msg, wp, (uint64_t)lp);
}
static LRESULT send_msg(Wnd *w, UINT msg, WPARAM wp, LPARAM lp) {
    if (!w) return 0;
    uint64_t proc = w->proc, h = w->h;
    return call_proc(proc, h, msg, wp, lp);
}

/* ------------------------------------------------------------- queues */
typedef struct { uint64_t hwnd; UINT msg; WPARAM wp; LPARAM lp; uint32_t time; POINT pt; } QMsg;
typedef struct Queue {
    uint32_t tid; QMsg *ring; int cap, head, n;
    int quit; int quit_code;
    pthread_cond_t cv;
} Queue;
static Queue g_q[64]; static int g_nq;
static POINT g_cursor;
static uint8_t g_keys[256];          /* 0x80 down, 0x01 toggled */

static Queue *queue_of(uint32_t tid, int create) {
    for (int i = 0; i < g_nq; i++) if (g_q[i].tid == tid) return &g_q[i];
    if (!create || g_nq == 64) return NULL;
    Queue *q = &g_q[g_nq++]; memset(q, 0, sizeof *q);
    q->tid = tid; q->cap = 4096; q->ring = calloc((size_t)q->cap, sizeof(QMsg));
    pthread_cond_init(&q->cv, NULL);
    return q;
}
/* lock held */
static int q_post(Queue *q, uint64_t hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (!q) return 0;
    if (q->n == q->cap) {
        /* full: drop the oldest mouse move first, else refuse (Windows refuses past 10000) */
        for (int i = 0; i < q->n; i++) {
            QMsg *m = &q->ring[(q->head + i) % q->cap];
            if (m->msg == WM_MOUSEMOVE || m->msg == WM_INPUT) { m->msg = WM_NULL; break; }
        }
        if (q->n == q->cap) return 0;
    }
    QMsg *m = &q->ring[(q->head + q->n) % q->cap];
    m->hwnd = hwnd; m->msg = msg; m->wp = wp; m->lp = lp; m->time = be_ticks_ms(); m->pt = g_cursor;
    q->n++;
    pthread_cond_broadcast(&q->cv);
    return 1;
}
static int post_to_window(uint64_t hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    pthread_mutex_lock(&g_lock);
    Wnd *w = wnd_find(hwnd); int ok = 0;
    if (w) ok = q_post(queue_of(w->tid, 1), hwnd, msg, wp, lp);
    pthread_mutex_unlock(&g_lock);
    return ok;
}

/* ------------------------------------------------------------- timers */
typedef struct { uint64_t hwnd, id, proc; uint32_t interval, due, tid; int on; } Timer;
static Timer g_timers[64];
static uint64_t g_next_timer_id = 0x7F00;

uint64_t w64_SetTimer(HWND hwnd, uint64_t id, UINT ms, uint64_t proc) {
    pthread_mutex_lock(&g_lock);
    uint64_t h = (uint64_t)(uintptr_t)hwnd;
    if (ms < 10) ms = 10;
    if (!h) id = g_next_timer_id++;                        /* thread timer: a fresh id */
    Timer *t = NULL;
    for (int i = 0; i < 64; i++) if (g_timers[i].on && g_timers[i].hwnd == h && g_timers[i].id == id) t = &g_timers[i];
    for (int i = 0; !t && i < 64; i++) if (!g_timers[i].on) t = &g_timers[i];
    if (!t) { pthread_mutex_unlock(&g_lock); return 0; }
    Wnd *w = wnd_find(h);
    *t = (Timer){ h, id, proc, ms, be_ticks_ms() + ms, w ? w->tid : cur_tid(), 1 };
    pthread_mutex_unlock(&g_lock);
    return h ? (id ? id : 1) : id;
}
BOOL w64_KillTimer(HWND hwnd, uint64_t id) {
    pthread_mutex_lock(&g_lock);
    BOOL ok = FALSE;
    for (int i = 0; i < 64; i++)
        if (g_timers[i].on && g_timers[i].hwnd == (uint64_t)(uintptr_t)hwnd && g_timers[i].id == id) { g_timers[i].on = 0; ok = TRUE; }
    pthread_mutex_unlock(&g_lock);
    return ok;
}
/* lock held: a due timer for this thread becomes a WM_TIMER (generated, not queued, as on Windows) */
static int timer_due(uint32_t tid, uint64_t hfilter, QMsg *out) {
    uint32_t now = be_ticks_ms();
    for (int i = 0; i < 64; i++) {
        Timer *t = &g_timers[i];
        if (!t->on || t->tid != tid || (int32_t)(now - t->due) < 0) continue;
        if (hfilter && hfilter != (uint64_t)-1 && t->hwnd != hfilter) continue;
        t->due = now + t->interval;
        *out = (QMsg){ t->hwnd, WM_TIMER, t->id, (LPARAM)t->proc, now, g_cursor };
        return 1;
    }
    return 0;
}

/* ------------------------------------------------------------- keyboard */
/* USB HID usage (= SDL scancode) -> virtual key, PS/2 set-1 scancode, extended */
typedef struct { uint8_t hid, vk, sc, ext; const char *name; } KeyDef;
static const KeyDef KEYS[] = {
    {40, 0x0D, 0x1C, 0, "Enter"}, {41, 0x1B, 0x01, 0, "Esc"}, {42, 0x08, 0x0E, 0, "Backspace"}, {43, 0x09, 0x0F, 0, "Tab"},
    {44, 0x20, 0x39, 0, "Space"}, {45, 0xBD, 0x0C, 0, "-"}, {46, 0xBB, 0x0D, 0, "="}, {47, 0xDB, 0x1A, 0, "["},
    {48, 0xDD, 0x1B, 0, "]"}, {49, 0xDC, 0x2B, 0, "\\"}, {51, 0xBA, 0x27, 0, ";"}, {52, 0xDE, 0x28, 0, "'"},
    {53, 0xC0, 0x29, 0, "`"}, {54, 0xBC, 0x33, 0, ","}, {55, 0xBE, 0x34, 0, "."}, {56, 0xBF, 0x35, 0, "/"},
    {57, 0x14, 0x3A, 0, "Caps Lock"},
    {58, 0x70, 0x3B, 0, "F1"}, {59, 0x71, 0x3C, 0, "F2"}, {60, 0x72, 0x3D, 0, "F3"}, {61, 0x73, 0x3E, 0, "F4"},
    {62, 0x74, 0x3F, 0, "F5"}, {63, 0x75, 0x40, 0, "F6"}, {64, 0x76, 0x41, 0, "F7"}, {65, 0x77, 0x42, 0, "F8"},
    {66, 0x78, 0x43, 0, "F9"}, {67, 0x79, 0x44, 0, "F10"}, {68, 0x7A, 0x57, 0, "F11"}, {69, 0x7B, 0x58, 0, "F12"},
    {70, 0x2C, 0x37, 1, "Prnt Scrn"}, {71, 0x91, 0x46, 0, "Scroll Lock"}, {72, 0x13, 0x45, 0, "Pause"},
    {73, 0x2D, 0x52, 1, "Insert"}, {74, 0x24, 0x47, 1, "Home"}, {75, 0x21, 0x49, 1, "Page Up"}, {76, 0x2E, 0x53, 1, "Delete"},
    {77, 0x23, 0x4F, 1, "End"}, {78, 0x22, 0x51, 1, "Page Down"}, {79, 0x27, 0x4D, 1, "Right"}, {80, 0x25, 0x4B, 1, "Left"},
    {81, 0x28, 0x50, 1, "Down"}, {82, 0x26, 0x48, 1, "Up"}, {83, 0x90, 0x45, 1, "Num Lock"},
    {84, 0x6F, 0x35, 1, "Num /"}, {85, 0x6A, 0x37, 0, "Num *"}, {86, 0x6D, 0x4A, 0, "Num -"}, {87, 0x6B, 0x4E, 0, "Num +"},
    {88, 0x0D, 0x1C, 1, "Num Enter"}, {89, 0x61, 0x4F, 0, "Num 1"}, {90, 0x62, 0x50, 0, "Num 2"}, {91, 0x63, 0x51, 0, "Num 3"},
    {92, 0x64, 0x4B, 0, "Num 4"}, {93, 0x65, 0x4C, 0, "Num 5"}, {94, 0x66, 0x4D, 0, "Num 6"}, {95, 0x67, 0x47, 0, "Num 7"},
    {96, 0x68, 0x48, 0, "Num 8"}, {97, 0x69, 0x49, 0, "Num 9"}, {98, 0x60, 0x52, 0, "Num 0"}, {99, 0x6E, 0x53, 0, "Num Del"},
    {224, 0x11, 0x1D, 0, "Ctrl"}, {225, 0x10, 0x2A, 0, "Shift"}, {226, 0x12, 0x38, 0, "Alt"}, {227, 0x5B, 0x5B, 1, "Left Windows"},
    {228, 0x11, 0x1D, 1, "Right Ctrl"}, {229, 0x10, 0x36, 0, "Right Shift"}, {230, 0x12, 0x38, 1, "Right Alt"}, {231, 0x5C, 0x5C, 1, "Right Windows"},
    {118, 0x5D, 0x5D, 1, "Application"},
};
#define NKEYS ((int)(sizeof KEYS / sizeof KEYS[0]))
static const char *const LETTER_SC = "\x1e\x30\x2e\x20\x12\x21\x22\x23\x17\x24\x25\x26\x32\x31\x18\x19\x10\x13\x1f\x14\x16\x2f\x11\x2d\x15\x2c";
static const uint8_t DIGIT_SC[10] = { 0x0B, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A };   /* '0'..'9' */

/* hid -> vk, sc, ext; 0 if unknown */
static int key_from_hid(int hid, int *vk, int *sc, int *ext) {
    if (hid >= 4 && hid <= 29) { *vk = 'A' + hid - 4; *sc = (uint8_t)LETTER_SC[hid - 4]; *ext = 0; return 1; }
    if (hid >= 30 && hid <= 39) { int d = hid == 39 ? 0 : hid - 29; *vk = '0' + d; *sc = DIGIT_SC[d]; *ext = 0; return 1; }
    if (hid == 270) { *vk = 0x1B; *sc = 0x01; *ext = 0; return 1; }      /* Android Back = Esc */
    for (int i = 0; i < NKEYS; i++) if (KEYS[i].hid == hid) { *vk = KEYS[i].vk; *sc = KEYS[i].sc; *ext = KEYS[i].ext; return 1; }
    return 0;
}
static int vk_to_sc(int vk, int *ext) {
    if (vk >= 'A' && vk <= 'Z') { *ext = 0; return (uint8_t)LETTER_SC[vk - 'A']; }
    if (vk >= '0' && vk <= '9') { *ext = 0; return DIGIT_SC[vk - '0']; }
    switch (vk) { case 0xA0: *ext = 0; return 0x2A; case 0xA1: *ext = 0; return 0x36; case 0xA2: *ext = 0; return 0x1D;
                  case 0xA3: *ext = 1; return 0x1D; case 0xA4: *ext = 0; return 0x38; case 0xA5: *ext = 1; return 0x38; }
    for (int i = 0; i < NKEYS; i++) if (KEYS[i].vk == vk) { *ext = KEYS[i].ext; return KEYS[i].sc; }
    *ext = 0; return 0;
}
static int sc_to_vk(int sc, int ext) {
    for (int i = 0; i < 26; i++) if ((uint8_t)LETTER_SC[i] == sc && !ext) return 'A' + i;
    for (int d = 0; d < 10; d++) if (DIGIT_SC[d] == sc && !ext) return '0' + d;
    for (int i = 0; i < NKEYS; i++) if (KEYS[i].sc == sc && KEYS[i].ext == ext) return KEYS[i].vk;
    for (int i = 0; i < NKEYS; i++) if (KEYS[i].sc == sc) return KEYS[i].vk;
    return 0;
}
static int vk_char(int vk, int shift) {
    if (vk >= 'A' && vk <= 'Z') return shift ^ ((g_keys[0x14] & 1) != 0) ? vk : vk + 32;
    if (vk >= '0' && vk <= '9') return shift ? ")!@#$%^&*("[vk - '0'] : vk;
    switch (vk) {
    case 0x20: return ' '; case 0x0D: return '\r'; case 0x08: return '\b'; case 0x09: return '\t'; case 0x1B: return 0x1B;
    case 0xBD: return shift ? '_' : '-'; case 0xBB: return shift ? '+' : '='; case 0xDB: return shift ? '{' : '[';
    case 0xDD: return shift ? '}' : ']'; case 0xDC: return shift ? '|' : '\\'; case 0xBA: return shift ? ':' : ';';
    case 0xDE: return shift ? '"' : '\''; case 0xC0: return shift ? '~' : '`'; case 0xBC: return shift ? '<' : ',';
    case 0xBE: return shift ? '>' : '.'; case 0xBF: return shift ? '?' : '/';
    case 0x6A: return '*'; case 0x6B: return '+'; case 0x6D: return '-'; case 0x6E: return '.'; case 0x6F: return '/';
    }
    if (vk >= 0x60 && vk <= 0x69 && (g_keys[0x90] & 1)) return '0' + vk - 0x60;
    return 0;
}

int16_t w64_GetKeyState(int vk) {
    int k = vk & 0xFF;
    return (int16_t)(((g_keys[k] & 0x80) ? 0x8000 : 0) | (g_keys[k] & 1));
}
int16_t w64_GetAsyncKeyState(int vk) { return (int16_t)((g_keys[vk & 0xFF] & 0x80) ? 0x8000 : 0); }
#define MAPVK_VK_TO_VSC 0
#define MAPVK_VSC_TO_VK 1
#define MAPVK_VK_TO_CHAR 2
#define MAPVK_VSC_TO_VK_EX 3
#define MAPVK_VK_TO_VSC_EX 4
UINT w64_MapVirtualKeyW(UINT code, UINT type) {
    int ext;
    switch (type) {
    case MAPVK_VK_TO_VSC: return (UINT)vk_to_sc((int)code, &ext);
    case MAPVK_VK_TO_VSC_EX: { int sc = vk_to_sc((int)code, &ext); return sc ? (UINT)(sc | (ext ? 0xE000 : 0)) : 0; }
    case MAPVK_VSC_TO_VK: case MAPVK_VSC_TO_VK_EX: {
        int e = (code & 0xFF00) == 0xE000, sc = (int)(code & 0xFF), vk = sc_to_vk(sc, e);
        if (type == MAPVK_VSC_TO_VK_EX) {
            if (vk == 0x10) vk = sc == 0x36 ? 0xA1 : 0xA0;
            else if (vk == 0x11) vk = e ? 0xA3 : 0xA2;
            else if (vk == 0x12) vk = e ? 0xA5 : 0xA4;
        }
        return (UINT)vk;
    }
    case MAPVK_VK_TO_CHAR: { int c = vk_char((int)code, 0); if (code >= 'A' && code <= 'Z') c = (int)code; return (UINT)c; }
    }
    return 0;
}
int w64_GetKeyNameTextW(LONG lparam, WCHAR *buf, int n) {
    if (!buf || n <= 0) return 0;
    int sc = (lparam >> 16) & 0xFF, ext = (lparam >> 24) & 1;
    char name[32] = "";
    int vk = sc_to_vk(sc, ext);
    if (vk >= 'A' && vk <= 'Z') { name[0] = (char)vk; name[1] = 0; }
    else if (vk >= '0' && vk <= '9' && !ext) { name[0] = (char)vk; name[1] = 0; }
    else for (int i = 0; i < NKEYS; i++) if (KEYS[i].sc == sc && KEYS[i].ext == ext) { snprintf(name, sizeof name, "%s", KEYS[i].name); break; }
    if (!name[0]) for (int i = 0; i < NKEYS; i++) if (KEYS[i].sc == sc) { snprintf(name, sizeof name, "%s", KEYS[i].name); break; }
    int k = 0; for (; name[k] && k + 1 < n; k++) buf[k] = (unsigned char)name[k];
    buf[k] = 0;
    return k;
}
BOOL w64_GetKeyboardLayoutNameW(WCHAR *buf) { if (!buf) return FALSE; a2w("00000409", buf, 9); return TRUE; }
uint64_t w64_GetKeyboardLayout(DWORD tid) { (void)tid; return 0x04090409; }

/* ------------------------------------------------------------- input -> messages */
static uint32_t mk_flags(void) {
    uint32_t f = 0;
    if (g_keys[0x01] & 0x80) f |= 0x0001;   /* MK_LBUTTON */
    if (g_keys[0x02] & 0x80) f |= 0x0002;   /* MK_RBUTTON */
    if (g_keys[0x10] & 0x80) f |= 0x0004;   /* MK_SHIFT */
    if (g_keys[0x11] & 0x80) f |= 0x0008;   /* MK_CONTROL */
    if (g_keys[0x04] & 0x80) f |= 0x0010;   /* MK_MBUTTON */
    if (g_keys[0x05] & 0x80) f |= 0x0020;   /* MK_XBUTTON1 */
    if (g_keys[0x06] & 0x80) f |= 0x0040;   /* MK_XBUTTON2 */
    return f;
}
static uint64_t input_target(HWND reg_target) {
    if (reg_target) return (uint64_t)(uintptr_t)reg_target;
    return g_focus ? g_focus : g_main;
}
static void post_input(uint64_t hwnd, UINT msg, WPARAM wp, LPARAM lp) { if (hwnd) post_to_window(hwnd, msg, wp, lp); }
static void release_all_keys(void) { for (int i = 0; i < 256; i++) g_keys[i] &= 0x01; }

static void focus_change(int gained);
static uint32_t g_last_input;
/* The game gets controller input only (RT64_DS4 not 0; always, unless a developer override sets 0).
 * Keyboard and mouse events (a connected keyboard or mouse) are dropped, so the game never switches its button prompts to PC and back (0.1.31:
 * "flickering between PC and controller input prompts"). */
static int pad_only(void) {
    static int v = -1;
    if (v < 0) { const char *e = getenv("RT64_DS4"); v = !(e && *e == '0'); if (v) w64_log("user32: controller-only input (keyboard and mouse events are not passed to the game)"); }
    return v;
}
static void handle_event(const U32Event *e) {
    HWND rt; int nolegacy;
    if ((e->type == UE_KEY || e->type == UE_MOUSEMOVE || e->type == UE_MOUSEBTN || e->type == UE_WHEEL) && pad_only()) {
        static int n; if (n < 3) { n++; w64_log("user32: %s event dropped (controller-only input)", e->type == UE_KEY ? "keyboard" : "mouse"); }
        return;
    }
    if (e->type == UE_KEY || e->type == UE_MOUSEMOVE || e->type == UE_MOUSEBTN || e->type == UE_WHEEL) g_last_input = be_ticks_ms();
    switch (e->type) {
    case UE_QUIT:
        w64_log("user32: close requested");
        if (g_main) post_to_window(g_main, WM_CLOSE, 0, 0);
        break;
    case UE_KEY: {
        int vk, sc, ext;
        if (!key_from_hid(e->hid, &vk, &sc, &ext)) break;
        int was = (g_keys[vk] & 0x80) != 0;
        int lr = vk == 0x10 ? (sc == 0x36 ? 0xA1 : 0xA0) : vk == 0x11 ? (ext ? 0xA3 : 0xA2) : vk == 0x12 ? (ext ? 0xA5 : 0xA4) : 0;
        if (e->down) { if (!was && (vk == 0x14 || vk == 0x90 || vk == 0x91)) g_keys[vk] ^= 1; g_keys[vk] |= 0x80; if (lr) g_keys[lr] |= 0x80; }
        else {
            if (lr) g_keys[lr] &= 0x01;
            int still = (vk == 0x10 && (g_keys[0xA0] | g_keys[0xA1]) & 0x80) || (vk == 0x11 && (g_keys[0xA2] | g_keys[0xA3]) & 0x80) ||
                        (vk == 0x12 && (g_keys[0xA4] | g_keys[0xA5]) & 0x80);
            if (!still) g_keys[vk] &= 0x01;
        }
        int alt = (g_keys[0x12] & 0x80) != 0;
        if (ri_registered(RI_KEYBOARD, &rt, &nolegacy)) {
            uint16_t fl = (uint16_t)((e->down ? 0 : 1) | (ext ? 2 : 0));
            UINT m = e->down ? (alt ? WM_SYSKEYDOWN : WM_KEYDOWN) : (alt || vk == 0x12 ? WM_SYSKEYUP : WM_KEYUP);
            uint64_t hr = ri_push_keyboard((uint16_t)sc, fl, (uint16_t)vk, m);
            post_input(input_target(rt), WM_INPUT, 0, (LPARAM)hr);
        } else nolegacy = 0;
        if (!nolegacy) {
            int sys = alt || vk == 0x12 || vk == 0x79;              /* Alt chords, Alt itself and F10 are system keys */
            UINT m = e->down ? (sys ? WM_SYSKEYDOWN : WM_KEYDOWN) : (sys ? WM_SYSKEYUP : WM_KEYUP);
            LPARAM lp = 1 | (LPARAM)sc << 16 | (LPARAM)ext << 24 | (LPARAM)(alt ? 1 : 0) << 29 |
                        (LPARAM)(e->down ? was : 1) << 30 | (LPARAM)(e->down ? 0 : 1) << 31;
            post_input(g_focus ? g_focus : g_main, m, (WPARAM)vk, lp);
        }
        break;
    }
    case UE_MOUSEMOVE:
        g_cursor.x = e->x; g_cursor.y = e->y;
        if (ri_registered(RI_MOUSE, &rt, &nolegacy) && (e->dx || e->dy)) {
            uint64_t hr = ri_push_mouse(0 /* MOUSE_MOVE_RELATIVE */, 0, 0, e->dx, e->dy);
            post_input(input_target(rt), WM_INPUT, 0, (LPARAM)hr);
        } else nolegacy = 0;
        if (!nolegacy) post_input(g_main, WM_MOUSEMOVE, mk_flags(), (LPARAM)((uint32_t)(uint16_t)e->x | (uint32_t)(uint16_t)e->y << 16));
        break;
    case UE_MOUSEBTN: {
        static const uint8_t VK[6] = { 0, 0x01, 0x04, 0x02, 0x05, 0x06 };
        static const UINT DN[6] = { 0, WM_LBUTTONDOWN, WM_MBUTTONDOWN, WM_RBUTTONDOWN, WM_XBUTTONDOWN, WM_XBUTTONDOWN };
        static const uint16_t RF[6][2] = { {0,0}, {2,1}, {0x20,0x10}, {8,4}, {0x80,0x40}, {0x200,0x100} };   /* RI_MOUSE_*_UP, _DOWN */
        int b = e->button < 1 || e->button > 5 ? 1 : e->button;
        if (e->down) g_keys[VK[b]] |= 0x80; else g_keys[VK[b]] &= 0x01;
        g_cursor.x = e->x; g_cursor.y = e->y;
        if (ri_registered(RI_MOUSE, &rt, &nolegacy)) {
            uint64_t hr = ri_push_mouse(0, RF[b][e->down ? 1 : 0], 0, 0, 0);
            post_input(input_target(rt), WM_INPUT, 0, (LPARAM)hr);
        } else nolegacy = 0;
        if (!nolegacy) {
            UINT m = DN[b] + (e->down ? 0 : 1);
            WPARAM wp = mk_flags() | (b >= 4 ? (WPARAM)(b - 3) << 16 : 0);
            post_input(g_main, m, wp, (LPARAM)((uint32_t)(uint16_t)e->x | (uint32_t)(uint16_t)e->y << 16));
        }
        break;
    }
    case UE_WHEEL:
        for (int axis = 0; axis < 2; axis++) {
            int d = axis ? e->hwheel : e->wheel; if (!d) continue;
            int16_t delta = (int16_t)(d * 120);
            if (ri_registered(RI_MOUSE, &rt, &nolegacy)) {
                uint64_t hr = ri_push_mouse(0, axis ? 0x800 : 0x400, delta, 0, 0);
                post_input(input_target(rt), WM_INPUT, 0, (LPARAM)hr);
            } else nolegacy = 0;
            if (!nolegacy) post_input(g_main, axis ? WM_MOUSEHWHEEL : WM_MOUSEWHEEL, mk_flags() | (WPARAM)(uint16_t)delta << 16,
                                      (LPARAM)((uint32_t)(uint16_t)g_cursor.x | (uint32_t)(uint16_t)g_cursor.y << 16));
        }
        break;
    case UE_FOCUS: focus_change(e->down); break;
    case UE_ACTIVE: focus_change(e->down); break;
    }
}
/* sent messages: delivered on the main window's thread, inside the message pump */
static void focus_change(int gained) {
    Wnd *w = wnd_get((HWND)(uintptr_t)g_main);
    if (!w) return;
    if (!gained) release_all_keys();
    w->iconic = !gained;
    w64_log("user32: app %s", gained ? "active" : "inactive");
    send_msg(w, WM_ACTIVATEAPP, (WPARAM)gained, (LPARAM)w->tid);
    send_msg(w, WM_NCACTIVATE, (WPARAM)gained, 0);
    send_msg(w, WM_ACTIVATE, gained ? WA_ACTIVE : WA_INACTIVE, 0);
    if (gained) { g_focus = g_active = w->h; send_msg(w, WM_SETFOCUS, 0, 0); }
    else { send_msg(w, WM_KILLFOCUS, 0, 0); g_focus = 0; }
}
static int g_pending_active = -1;
void u32_app_active(int active) { g_pending_active = active; }

/* the main window's thread pumps the backend */
static void pump(void) {
    if (!g_main) return;
    Wnd *w = wnd_get((HWND)(uintptr_t)g_main);
    if (!w || w->tid != cur_tid()) return;
    if (g_pending_active >= 0) { int a = g_pending_active; g_pending_active = -1; focus_change(a); }
    U32Event e;
    for (int i = 0; i < 256 && be_poll(&e); i++) handle_event(&e);
}

/* ------------------------------------------------------------- message API */
static void write_msg(uint8_t *out, const QMsg *m) {
    memset(out, 0, 48);
    memcpy(out, &m->hwnd, 8); memcpy(out + 8, &m->msg, 4); memcpy(out + 16, &m->wp, 8); memcpy(out + 24, &m->lp, 8);
    memcpy(out + 32, &m->time, 4); memcpy(out + 36, &m->pt, 8);
}
static int in_range(UINT msg, UINT lo, UINT hi) { return (!lo && !hi) || (msg >= lo && msg <= hi); }
/* lock held */
static int take(Queue *q, uint64_t hf, UINT lo, UINT hi, int remove, QMsg *out) {
    for (int i = 0; i < q->n; i++) {
        QMsg *m = &q->ring[(q->head + i) % q->cap];
        if (m->msg == WM_NULL && m->hwnd == 0 && m->wp == 0) {}   /* a dropped slot still counts as a message */
        int hok = !hf || (hf == (uint64_t)-1 ? m->hwnd == 0 : m->hwnd == hf);
        if (!hok || !in_range(m->msg, lo, hi)) continue;
        *out = *m;
        if (remove) {
            for (int j = i; j > 0; j--) q->ring[(q->head + j) % q->cap] = q->ring[(q->head + j - 1) % q->cap];
            q->head = (q->head + 1) % q->cap; q->n--;
        }
        return 1;
    }
    return 0;
}
static int peek(uint8_t *out, uint64_t hf, UINT lo, UINT hi, UINT flags) {
    pump();
    uint32_t tid = cur_tid();
    pthread_mutex_lock(&g_lock);
    Queue *q = queue_of(tid, 1);
    QMsg m; int got = take(q, hf, lo, hi, flags & PM_REMOVE, &m);
    if (!got && q->quit) {
        m = (QMsg){ 0, WM_QUIT, (WPARAM)q->quit_code, 0, be_ticks_ms(), g_cursor };
        if (flags & PM_REMOVE) q->quit = 0;
        got = 1;
    }
    if (!got && in_range(WM_TIMER, lo, hi)) got = timer_due(tid, hf, &m);
    pthread_mutex_unlock(&g_lock);
    if (got && out) write_msg(out, &m);
    return got;
}
BOOL w64_PeekMessageW(uint8_t *msg, HWND h, UINT lo, UINT hi, UINT flags) {
    return peek(msg, (uint64_t)(uintptr_t)h, lo, hi, flags) ? TRUE : FALSE;
}
BOOL w64_PeekMessageA(uint8_t *msg, HWND h, UINT lo, UINT hi, UINT flags) { return w64_PeekMessageW(msg, h, lo, hi, flags); }
/* block for a message: wake every 5 ms to pump the backend and check timers */
static void wait_queue(void) {
    uint32_t tid = cur_tid();
    pthread_mutex_lock(&g_lock);
    Queue *q = queue_of(tid, 1);
    if (!q->n && !q->quit) {
        struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 5000000; if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
        pthread_cond_timedwait(&q->cv, &g_lock, &ts);
    }
    pthread_mutex_unlock(&g_lock);
}
BOOL w64_GetMessageW(uint8_t *msg, HWND h, UINT lo, UINT hi) {
    uint8_t tmp[48];
    for (;;) {
        if (peek(tmp, (uint64_t)(uintptr_t)h, lo, hi, PM_REMOVE)) {
            if (msg) memcpy(msg, tmp, 48);
            UINT m; memcpy(&m, tmp + 8, 4);
            return m == WM_QUIT ? FALSE : TRUE;
        }
        wait_queue();
    }
}
BOOL w64_WaitMessage(void) {
    for (;;) {
        if (peek(NULL, 0, 0, 0, 0)) return TRUE;
        wait_queue();
    }
}
BOOL w64_TranslateMessage(const uint8_t *msg) {
    if (!msg) return FALSE;
    UINT m; uint64_t hwnd; WPARAM wp; LPARAM lp;
    memcpy(&hwnd, msg, 8); memcpy(&m, msg + 8, 4); memcpy(&wp, msg + 16, 8); memcpy(&lp, msg + 24, 8);
    if (m != WM_KEYDOWN && m != WM_SYSKEYDOWN) return m == WM_KEYUP || m == WM_SYSKEYUP;
    int ch = vk_char((int)wp, (g_keys[0x10] & 0x80) != 0);
    if (ch && !(g_keys[0x11] & 0x80)) post_to_window(hwnd, m == WM_SYSKEYDOWN ? WM_SYSCHAR : WM_CHAR, (WPARAM)ch, lp);
    return TRUE;
}
LRESULT w64_DispatchMessageW(const uint8_t *msg) {
    if (!msg) return 0;
    UINT m; uint64_t hwnd; WPARAM wp; LPARAM lp;
    memcpy(&hwnd, msg, 8); memcpy(&m, msg + 8, 4); memcpy(&wp, msg + 16, 8); memcpy(&lp, msg + 24, 8);
    if (m == WM_TIMER && lp) return (LRESULT)guest_call4((uint64_t)lp, hwnd, m, wp, be_ticks_ms());
    if (!hwnd || m == WM_NULL) return 0;
    Wnd *w = wnd_get((HWND)(uintptr_t)hwnd);
    if (!w) { w64_set_last_error(ERROR_INVALID_WINDOW_HANDLE); return 0; }
    return call_proc(w->proc, hwnd, m, wp, lp);
}
LRESULT w64_DispatchMessageA(const uint8_t *msg) { return w64_DispatchMessageW(msg); }
BOOL w64_PostMessageW(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    if (!h) {   /* thread message to the caller */
        pthread_mutex_lock(&g_lock); int ok = q_post(queue_of(cur_tid(), 1), 0, m, wp, lp); pthread_mutex_unlock(&g_lock);
        return ok;
    }
    if ((uint64_t)(uintptr_t)h == 0xFFFF) { w64_log("user32: PostMessage(HWND_BROADCAST, %#x) ignored", m); return TRUE; }
    if (!post_to_window((uint64_t)(uintptr_t)h, m, wp, lp)) { w64_set_last_error(ERROR_INVALID_WINDOW_HANDLE); return FALSE; }
    return TRUE;
}
BOOL w64_PostMessageA(HWND h, UINT m, WPARAM wp, LPARAM lp) { return w64_PostMessageW(h, m, wp, lp); }
BOOL w64_PostThreadMessageW(DWORD tid, UINT m, WPARAM wp, LPARAM lp) {
    pthread_mutex_lock(&g_lock); int ok = q_post(queue_of(tid, 1), 0, m, wp, lp); pthread_mutex_unlock(&g_lock);
    if (!ok) w64_set_last_error(1444);  /* ERROR_INVALID_THREAD_ID */
    return ok;
}
void w64_PostQuitMessage(int code) {
    pthread_mutex_lock(&g_lock);
    Queue *q = queue_of(cur_tid(), 1); q->quit = 1; q->quit_code = code; pthread_cond_broadcast(&q->cv);
    pthread_mutex_unlock(&g_lock);
    w64_log("user32: PostQuitMessage(%d)", code);
}
LRESULT w64_SendMessageW(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    if ((uint64_t)(uintptr_t)h == 0xFFFF) return 0;
    Wnd *w = wnd_get(h);
    if (!w) { w64_set_last_error(ERROR_INVALID_WINDOW_HANDLE); return 0; }
    return send_msg(w, m, wp, lp);
}
LRESULT w64_SendMessageA(HWND h, UINT m, WPARAM wp, LPARAM lp) { return w64_SendMessageW(h, m, wp, lp); }
LRESULT w64_CallWindowProcW(uint64_t proc, HWND h, UINT m, WPARAM wp, LPARAM lp) {
    return call_proc(proc, (uint64_t)(uintptr_t)h, m, wp, lp);
}

static uint16_t g_next_regmsg = 0xC000;
static struct { WCHAR name[80]; UINT id; } g_regmsg[64]; static int g_nregmsg;
UINT w64_RegisterWindowMessageW(LPCWSTR name) {
    if (!name) return 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_nregmsg; i++) if (wcs_ieq(g_regmsg[i].name, name)) { UINT id = g_regmsg[i].id; pthread_mutex_unlock(&g_lock); return id; }
    UINT id = 0;
    if (g_nregmsg < 64) { wcopy(g_regmsg[g_nregmsg].name, name, 80); id = g_regmsg[g_nregmsg++].id = g_next_regmsg++; }
    pthread_mutex_unlock(&g_lock);
    return id;
}

/* ------------------------------------------------------------- DefWindowProc */
BOOL w64_DestroyWindow(HWND h);
static LRESULT def_proc(uint64_t h, UINT msg, WPARAM wp, LPARAM lp) {
    (void)lp;
    switch (msg) {
    case WM_NCCREATE: return TRUE;
    case WM_CLOSE: w64_DestroyWindow((HWND)(uintptr_t)h); return 0;
    case WM_SYSCOMMAND: if ((wp & 0xFFF0) == SC_CLOSE) { Wnd *w = wnd_get((HWND)(uintptr_t)h); send_msg(w, WM_CLOSE, 0, 0); } return 0;
    case WM_ERASEBKGND: return 1;
    case WM_NCHITTEST: return 1;           /* HTCLIENT */
    case WM_NCACTIVATE: return TRUE;
    case WM_SETCURSOR: return FALSE;
    case WM_ACTIVATE: if (LOWORD_(wp) != WA_INACTIVE) g_focus = h; return 0;
    case WM_SYSKEYDOWN: if (wp == 0x73 && (lp & (1LL << 29))) { Wnd *w = wnd_get((HWND)(uintptr_t)h); send_msg(w, WM_CLOSE, 0, 0); } return 0;  /* Alt+F4 */
    case WM_SYSCHAR: return 0;
    default: return 0;
    }
}
LRESULT w64_DefWindowProcW(HWND h, UINT msg, WPARAM wp, LPARAM lp) { return def_proc((uint64_t)(uintptr_t)h, msg, wp, lp); }
LRESULT w64_DefWindowProcA(HWND h, UINT msg, WPARAM wp, LPARAM lp) { return def_proc((uint64_t)(uintptr_t)h, msg, wp, lp); }

/* ------------------------------------------------------------- window creation */
static void size_moved(Wnd *w) {
    send_msg(w, WM_SIZE, w->iconic ? 1 : SIZE_RESTORED, (LPARAM)((uint32_t)(uint16_t)w->w | (uint32_t)(uint16_t)w->h_ << 16));
    send_msg(w, WM_MOVE, 0, (LPARAM)((uint32_t)(uint16_t)w->x | (uint32_t)(uint16_t)w->y << 16));
}
static void show(Wnd *w, int on) {
    if (!w || w->visible == on) return;
    w->visible = on;
    if (on) w->style |= WS_VISIBLE; else w->style &= ~WS_VISIBLE;
    if (on) ensure_backend(w);
    if (w->be) be_window_show(w->be, on);
    send_msg(w, WM_SHOWWINDOW, (WPARAM)on, 0);
    if (on && w->h == g_main) {
        g_active = g_focus = w->h;
        send_msg(w, WM_ACTIVATEAPP, TRUE, (LPARAM)w->tid);
        send_msg(w, WM_NCACTIVATE, TRUE, 0);
        send_msg(w, WM_ACTIVATE, WA_ACTIVE, 0);
        send_msg(w, WM_SETFOCUS, 0, 0);
        size_moved(w);
    }
}
HWND w64_CreateWindowExW(DWORD ex, LPCWSTR cls, LPCWSTR name, DWORD style, int x, int y, int cw, int ch,
                         HWND parent, uint64_t menu, uint64_t hinst, uint64_t param) {
    pthread_mutex_lock(&g_lock);
    Cls *c = cls_find(cls);
    if (!c || g_nwnd == 64) {
        pthread_mutex_unlock(&g_lock);
        char n8[160]; w2u8(cls, n8, sizeof n8);
        w64_log("user32: CreateWindowExW: class \"%s\" %s", n8, c ? "ok but too many windows" : "not registered");
        w64_set_last_error(c ? 1158 : ERROR_CANNOT_FIND_WND_CLASS);
        return NULL;
    }
    Wnd *w = NULL;
    for (int i = 0; i < g_nwnd; i++) if (!g_wnd[i].alive) { w = &g_wnd[i]; break; }
    if (!w) w = &g_wnd[g_nwnd++];
    memset(w, 0, sizeof *w);
    w->h = g_next_hwnd; g_next_hwnd += 0x10; w->alive = 1;
    w->proc = c->proc; w->hinst = hinst; w->id = menu; w->parent = (uint64_t)(uintptr_t)parent;
    w->style = style & ~WS_VISIBLE; w->exstyle = ex; w->atom = c->atom;
    w->nextra = c->wnd_extra > 256 ? 256 : c->wnd_extra < 0 ? 0 : c->wnd_extra;
    int sw, sh; u32_screen_size(&sw, &sh);
    w->x = x == CW_USEDEFAULT_ ? 0 : x; w->y = (x == CW_USEDEFAULT_ || y == CW_USEDEFAULT_) ? 0 : y;
    w->w = cw == CW_USEDEFAULT_ || cw <= 0 ? sw : cw; w->h_ = cw == CW_USEDEFAULT_ || ch == CW_USEDEFAULT_ || ch <= 0 ? sh : ch;
    w->tid = cur_tid();
    if (name) w2u8(name, w->title, sizeof w->title);
    queue_of(w->tid, 1);
    pthread_mutex_unlock(&g_lock);
    char n8[160]; w2u8(cls, n8, sizeof n8);
    w64_log("user32: CreateWindowExW class \"%s\" title \"%s\" style %#x ex %#x %d,%d %dx%d parent %#llx -> %#llx",
            n8, w->title, style, ex, w->x, w->y, w->w, w->h_, (unsigned long long)w->parent, (unsigned long long)w->h);

    /* CREATESTRUCTW (x64): lpCreateParams, hInstance, hMenu, hwndParent, cy, cx, y, x, style, lpszName, lpszClass, dwExStyle */
    uint8_t cs[80] __attribute__((aligned(16))); memset(cs, 0, sizeof cs);
    uint64_t pname = (uint64_t)(uintptr_t)name, pcls = (uint64_t)(uintptr_t)cls, par = w->parent;
    int32_t v[5] = { w->h_, w->w, w->y, w->x, (int32_t)style };
    memcpy(cs, &param, 8); memcpy(cs + 8, &hinst, 8); memcpy(cs + 16, &menu, 8); memcpy(cs + 24, &par, 8);
    memcpy(cs + 32, v, 20); memcpy(cs + 56, &pname, 8); memcpy(cs + 64, &pcls, 8); memcpy(cs + 72, &ex, 4);
    if (!send_msg(w, WM_NCCREATE, 0, (LPARAM)(uintptr_t)cs)) {
        w64_log("user32: WM_NCCREATE refused for %#llx", (unsigned long long)w->h);
        w->alive = 0; return NULL;
    }
    if (send_msg(w, WM_CREATE, 0, (LPARAM)(uintptr_t)cs) == -1) {
        w64_log("user32: WM_CREATE refused for %#llx", (unsigned long long)w->h);
        send_msg(w, WM_DESTROY, 0, 0); send_msg(w, WM_NCDESTROY, 0, 0);
        w->alive = 0; return NULL;
    }
    if (!w->alive) return NULL;
    size_moved(w);
    if (style & WS_VISIBLE) show(w, 1);
    return (HWND)(uintptr_t)w->h;
}
HWND w64_CreateWindowExA(DWORD ex, LPCSTR cls, LPCSTR name, DWORD style, int x, int y, int cw, int ch,
                         HWND parent, uint64_t menu, uint64_t hinst, uint64_t param) {
    WCHAR wc[128], wn[128];
    if ((uintptr_t)cls >= 0x10000) a2w(cls, wc, 128);
    if (name) a2w(name, wn, 128);
    return w64_CreateWindowExW(ex, (uintptr_t)cls < 0x10000 ? (LPCWSTR)cls : wc, name ? wn : NULL, style, x, y, cw, ch, parent, menu, hinst, param);
}
BOOL w64_DestroyWindow(HWND h) {
    Wnd *w = wnd_get(h);
    if (!w) { w64_set_last_error(ERROR_INVALID_WINDOW_HANDLE); return FALSE; }
    w64_log("user32: DestroyWindow %#llx", (unsigned long long)w->h);
    if (w->visible) { w->visible = 0; send_msg(w, WM_SHOWWINDOW, FALSE, 0); }
    send_msg(w, WM_DESTROY, 0, 0);
    send_msg(w, WM_NCDESTROY, 0, 0);
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < 64; i++) if (g_timers[i].on && g_timers[i].hwnd == w->h) g_timers[i].on = 0;
    if (w->be) { be_window_destroy(w->be); w->be = NULL; g_be_taken = 0; }
    if (g_main == w->h) g_main = 0;
    if (g_focus == w->h) g_focus = 0;
    if (g_active == w->h) g_active = 0;
    w->alive = 0;
    pthread_mutex_unlock(&g_lock);
    return TRUE;
}
BOOL w64_ShowWindow(HWND h, int cmd) {
    Wnd *w = wnd_get(h); if (!w) return FALSE;
    int was = w->visible;
    if (cmd == SW_MINIMIZE || cmd == 2 || cmd == 7) w->iconic = 1;
    else if (cmd != SW_HIDE) w->iconic = 0;
    show(w, cmd != SW_HIDE);
    return was;
}
BOOL w64_UpdateWindow(HWND h) { return wnd_get(h) != NULL; }
BOOL w64_SetWindowPos(HWND h, HWND after, int x, int y, int cx, int cy, UINT fl) {
    (void)after;
    Wnd *w = wnd_get(h); if (!w) { w64_set_last_error(ERROR_INVALID_WINDOW_HANDLE); return FALSE; }
    int changed = 0;
    if (!(fl & SWP_NOMOVE) && (w->x != x || w->y != y)) { w->x = x; w->y = y; changed = 1; }
    if (!(fl & SWP_NOSIZE) && cx > 0 && cy > 0 && (w->w != cx || w->h_ != cy)) {
        w->w = cx; w->h_ = cy; changed = 1;
        if (w->h == g_main) be_set_client_size(cx, cy);
    }
    if (changed) { w64_log("user32: SetWindowPos %#llx -> %d,%d %dx%d", (unsigned long long)w->h, w->x, w->y, w->w, w->h_); size_moved(w); }
    if (fl & SWP_SHOWWINDOW) show(w, 1);
    if (fl & SWP_HIDEWINDOW) show(w, 0);
    return TRUE;
}
BOOL w64_GetClientRect(HWND h, RECT *r) {
    Wnd *w = wnd_get(h); if (!w || !r) { w64_set_last_error(ERROR_INVALID_WINDOW_HANDLE); return FALSE; }
    *r = (RECT){ 0, 0, w->w, w->h_ }; return TRUE;
}
BOOL w64_GetWindowRect(HWND h, RECT *r) {
    Wnd *w = wnd_get(h); if (!w || !r) { w64_set_last_error(ERROR_INVALID_WINDOW_HANDLE); return FALSE; }
    *r = (RECT){ w->x, w->y, w->x + w->w, w->y + w->h_ }; return TRUE;
}
BOOL w64_AdjustWindowRect(RECT *r, DWORD style, BOOL menu) { (void)style; (void)menu; return r != NULL; }   /* no frames */
BOOL w64_AdjustWindowRectEx(RECT *r, DWORD style, BOOL menu, DWORD ex) { (void)ex; return w64_AdjustWindowRect(r, style, menu); }
BOOL w64_ClientToScreen(HWND h, POINT *p) { Wnd *w = wnd_get(h); if (!w || !p) return FALSE; p->x += w->x; p->y += w->y; return TRUE; }
BOOL w64_ScreenToClient(HWND h, POINT *p) { Wnd *w = wnd_get(h); if (!w || !p) return FALSE; p->x -= w->x; p->y -= w->y; return TRUE; }
BOOL w64_IsWindow(HWND h) { return wnd_get(h) != NULL; }
BOOL w64_IsWindowVisible(HWND h) { Wnd *w = wnd_get(h); return w && w->visible; }
BOOL w64_IsIconic(HWND h) { Wnd *w = wnd_get(h); return w && w->iconic; }
HWND w64_GetParent(HWND h) { Wnd *w = wnd_get(h); return w && w->parent != HWND_MESSAGE_ ? (HWND)(uintptr_t)w->parent : NULL; }
HWND w64_GetFocus(void) { return (HWND)(uintptr_t)g_focus; }
HWND w64_SetFocus(HWND h) {
    uint64_t old = g_focus; Wnd *w = wnd_get(h);
    if (!h) { g_focus = 0; return (HWND)(uintptr_t)old; }
    if (!w) { w64_set_last_error(ERROR_INVALID_WINDOW_HANDLE); return NULL; }
    if (old != w->h) {
        if (old) { Wnd *o = wnd_get((HWND)(uintptr_t)old); send_msg(o, WM_KILLFOCUS, w->h, 0); }
        g_focus = w->h; send_msg(w, WM_SETFOCUS, old, 0);
    }
    return (HWND)(uintptr_t)old;
}
HWND w64_GetForegroundWindow(void) { return (HWND)(uintptr_t)(g_active ? g_active : g_main); }
BOOL w64_SetForegroundWindow(HWND h) { return wnd_get(h) != NULL; }
HWND w64_GetActiveWindow(void) { return (HWND)(uintptr_t)g_active; }
HWND w64_GetDesktopWindow(void) { return (HWND)(uintptr_t)0x10000; }
DWORD w64_GetWindowThreadProcessId(HWND h, DWORD *pid) {
    Wnd *w = wnd_get(h);
    if (pid) *pid = w ? 0x1234u : 0;      /* the core's process id (core/threads.c PID) */
    return w ? w->tid : 0;
}

#define GWLP_WNDPROC (-4)
#define GWLP_HINSTANCE (-6)
#define GWLP_HWNDPARENT (-8)
#define GWLP_ID (-12)
#define GWL_STYLE (-16)
#define GWL_EXSTYLE (-20)
#define GWLP_USERDATA (-21)
static int64_t get_long(HWND h, int idx, int wide) {
    Wnd *w = wnd_get(h); if (!w) { w64_set_last_error(ERROR_INVALID_WINDOW_HANDLE); return 0; }
    switch (idx) {
    case GWLP_WNDPROC: return (int64_t)w->proc;
    case GWLP_HINSTANCE: return (int64_t)w->hinst;
    case GWLP_HWNDPARENT: return (int64_t)w->parent;
    case GWLP_ID: return (int64_t)w->id;
    case GWL_STYLE: return (int32_t)(w->style | (w->visible ? WS_VISIBLE : 0));
    case GWL_EXSTYLE: return (int32_t)w->exstyle;
    case GWLP_USERDATA: return (int64_t)w->user;
    }
    int n = wide ? 8 : 4;
    if (idx < 0 || idx + n > w->nextra) { w64_set_last_error(1413); return 0; }   /* ERROR_INVALID_INDEX */
    int64_t v = 0; memcpy(&v, w->extra + idx, (size_t)n);
    return wide ? v : (int32_t)v;
}
static int64_t set_long(HWND h, int idx, int64_t val, int wide) {
    Wnd *w = wnd_get(h); if (!w) { w64_set_last_error(ERROR_INVALID_WINDOW_HANDLE); return 0; }
    int64_t old = get_long(h, idx, wide);
    switch (idx) {
    case GWLP_WNDPROC: w->proc = (uint64_t)val; return old;
    case GWLP_HINSTANCE: w->hinst = (uint64_t)val; return old;
    case GWLP_HWNDPARENT: w->parent = (uint64_t)val; return old;
    case GWLP_ID: w->id = (uint64_t)val; return old;
    case GWL_STYLE: w->style = (uint32_t)val & ~WS_VISIBLE; return old;
    case GWL_EXSTYLE: w->exstyle = (uint32_t)val; return old;
    case GWLP_USERDATA: w->user = (uint64_t)val; return old;
    }
    int n = wide ? 8 : 4;
    if (idx < 0 || idx + n > w->nextra) { w64_set_last_error(1413); return 0; }
    memcpy(w->extra + idx, &val, (size_t)n);
    return old;
}
int64_t w64_GetWindowLongPtrW(HWND h, int i) { return get_long(h, i, 1); }
int64_t w64_SetWindowLongPtrW(HWND h, int i, int64_t v) { return set_long(h, i, v, 1); }
LONG w64_GetWindowLongW(HWND h, int i) { return (LONG)get_long(h, i, 0); }
LONG w64_SetWindowLongW(HWND h, int i, LONG v) { return (LONG)set_long(h, i, v, 0); }

/* WINDOWINFO: cbSize, rcWindow, rcClient, dwStyle, dwExStyle, dwWindowStatus, cxWindowBorders, cyWindowBorders, atomWindowType, wCreatorVersion */
BOOL w64_GetWindowInfo(HWND h, uint8_t *wi) {
    Wnd *w = wnd_get(h); if (!w || !wi) { w64_set_last_error(ERROR_INVALID_WINDOW_HANDLE); return FALSE; }
    RECT rw = { w->x, w->y, w->x + w->w, w->y + w->h_ };
    uint32_t cb = 60, st = w->style | (w->visible ? WS_VISIBLE : 0), status = w->h == g_active ? 1 : 0, zero = 0;
    uint16_t ver = 0x0400;
    memcpy(wi, &cb, 4); memcpy(wi + 4, &rw, 16); memcpy(wi + 20, &rw, 16);
    memcpy(wi + 36, &st, 4); memcpy(wi + 40, &w->exstyle, 4); memcpy(wi + 44, &status, 4);
    memcpy(wi + 48, &zero, 4); memcpy(wi + 52, &zero, 4); memcpy(wi + 56, &w->atom, 2); memcpy(wi + 58, &ver, 2);
    return TRUE;
}

/* ------------------------------------------------------------- monitors & display */
#define HMON_PRIMARY ((uint64_t)0x00010001)
uint64_t w64_MonitorFromWindow(HWND h, DWORD fl) { (void)h; (void)fl; return HMON_PRIMARY; }
uint64_t w64_MonitorFromPoint(uint64_t pt, DWORD fl) { (void)pt; (void)fl; return HMON_PRIMARY; }
uint64_t w64_MonitorFromRect(const RECT *r, DWORD fl) { (void)r; (void)fl; return HMON_PRIMARY; }
BOOL w64_GetMonitorInfoW(uint64_t hmon, uint8_t *mi) {
    if (hmon != HMON_PRIMARY || !mi) { w64_set_last_error(87); return FALSE; }
    uint32_t cb; memcpy(&cb, mi, 4);
    int sw, sh; u32_screen_size(&sw, &sh);
    RECT r = { 0, 0, sw, sh }; uint32_t fl = 1;   /* MONITORINFOF_PRIMARY */
    memcpy(mi + 4, &r, 16); memcpy(mi + 20, &r, 16); memcpy(mi + 36, &fl, 4);
    if (cb >= 104) a2w("\\\\.\\DISPLAY1", (WCHAR *)(mi + 40), 32);
    return TRUE;
}
BOOL w64_GetMonitorInfoA(uint64_t hmon, uint8_t *mi) {
    if (hmon != HMON_PRIMARY || !mi) return FALSE;
    uint32_t cb; memcpy(&cb, mi, 4);
    int sw, sh; u32_screen_size(&sw, &sh);
    RECT r = { 0, 0, sw, sh }; uint32_t fl = 1;
    memcpy(mi + 4, &r, 16); memcpy(mi + 20, &r, 16); memcpy(mi + 36, &fl, 4);
    if (cb >= 72) strcpy((char *)mi + 40, "\\\\.\\DISPLAY1");
    return TRUE;
}
BOOL w64_EnumDisplayMonitors(uint64_t hdc, const RECT *clip, uint64_t proc, int64_t data) {
    (void)clip;
    if (!proc) return FALSE;
    int sw, sh; u32_screen_size(&sw, &sh);
    RECT r = { 0, 0, sw, sh };
    return (BOOL)guest_call4(proc, HMON_PRIMARY, hdc, (uint64_t)(uintptr_t)&r, (uint64_t)data) ? TRUE : TRUE;
}
/* DEVMODEW: dmDeviceName[32] @0, dmSpecVersion @64, dmDriverVersion @66, dmSize @68, dmDriverExtra @70, dmFields @72,
 * dmPosition @76, dmDisplayOrientation @84, dmDisplayFixedOutput @88, dmLogPixels @166, dmBitsPerPel @168,
 * dmPelsWidth @172, dmPelsHeight @176, dmDisplayFlags @180, dmDisplayFrequency @184 */
#define ENUM_CURRENT_SETTINGS ((DWORD)-1)
#define ENUM_REGISTRY_SETTINGS ((DWORD)-2)
BOOL w64_EnumDisplaySettingsW(LPCWSTR dev, DWORD mode, uint8_t *dm) {
    (void)dev;
    if (!dm) return FALSE;
    if (mode != ENUM_CURRENT_SETTINGS && mode != ENUM_REGISTRY_SETTINGS && mode != 0) return FALSE;   /* one mode */
    int sw, sh; u32_screen_size(&sw, &sh);
    uint16_t size; memcpy(&size, dm + 68, 2);
    uint16_t extra; memcpy(&extra, dm + 70, 2);
    memset(dm, 0, size >= 188 ? 188 : 188);
    a2w("\\\\.\\DISPLAY1", (WCHAR *)dm, 32);
    uint16_t spec = 0x0401, sz = 220; memcpy(dm + 64, &spec, 2); memcpy(dm + 68, &sz, 2); memcpy(dm + 70, &extra, 2);
    uint32_t fields = 0x00000020 | 0x00040000 | 0x00080000 | 0x00100000 | 0x00200000 | 0x00400000 | 0x00000080;
    /* DM_POSITION | DM_BITSPERPEL | DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFLAGS | DM_DISPLAYFREQUENCY | DM_DISPLAYORIENTATION */
    uint32_t bpp = 32, w = (uint32_t)sw, h = (uint32_t)sh, hz = 60;
    memcpy(dm + 72, &fields, 4); memcpy(dm + 168, &bpp, 4); memcpy(dm + 172, &w, 4); memcpy(dm + 176, &h, 4); memcpy(dm + 184, &hz, 4);
    return TRUE;
}
/* DISPLAY_DEVICEW: cb @0, DeviceName[32] @4, DeviceString[128] @68, StateFlags @324, DeviceID[128] @328, DeviceKey[128] @584 */
BOOL w64_EnumDisplayDevicesW(LPCWSTR dev, DWORD idx, uint8_t *dd, DWORD flags) {
    (void)flags;
    if (!dd || idx > 0) return FALSE;
    uint32_t cb; memcpy(&cb, dd, 4);
    uint8_t tmp[840]; memset(tmp, 0, sizeof tmp);
    memcpy(tmp, &cb, 4);
    uint32_t st;
    if (!dev) {                       /* adapters */
        a2w("\\\\.\\DISPLAY1", (WCHAR *)(tmp + 4), 32);
        a2w("Android GPU (Vulkan)", (WCHAR *)(tmp + 68), 128);
        st = 0x1 | 0x4;               /* DISPLAY_DEVICE_ATTACHED_TO_DESKTOP | PRIMARY_DEVICE */
        a2w("PCI\\VEN_0000&DEV_0000", (WCHAR *)(tmp + 328), 128);
    } else {                          /* monitors of \\.\DISPLAY1 */
        a2w("\\\\.\\DISPLAY1\\Monitor0", (WCHAR *)(tmp + 4), 32);
        a2w("Generic PnP Monitor", (WCHAR *)(tmp + 68), 128);
        st = 0x1 | 0x2;               /* DISPLAY_DEVICE_ACTIVE | ATTACHED */
        a2w("MONITOR\\Default_Monitor", (WCHAR *)(tmp + 328), 128);
    }
    memcpy(tmp + 324, &st, 4);
    memcpy(dd, tmp, cb > 840 ? 840 : cb);
    return TRUE;
}

/* ------------------------------------------------------------- metrics */
int w64_GetSystemMetrics(int i) {
    int sw, sh; u32_screen_size(&sw, &sh);
    switch (i) {
    case 0: case 16: case 61: case 78: return sw;     /* SM_CXSCREEN, CXFULLSCREEN, CXMAXIMIZED, CXVIRTUALSCREEN */
    case 1: case 17: case 62: case 79: return sh;     /* SM_CYSCREEN, CYFULLSCREEN, CYMAXIMIZED, CYVIRTUALSCREEN */
    case 76: case 77: return 0;                       /* SM_X/YVIRTUALSCREEN */
    case 80: return 1;                                /* SM_CMONITORS */
    case 81: return 1;                                /* SM_SAMEDISPLAYFORMAT */
    case 2: case 3: case 9: case 10: case 20: case 21: return 17;   /* scroll bars */
    case 4: return 23;                                /* SM_CYCAPTION */
    case 5: case 6: return 1;                         /* SM_CXBORDER, CYBORDER */
    case 7: case 8: return 3;                         /* SM_CXDLGFRAME */
    case 11: case 12: return 32;                      /* SM_CXICON */
    case 13: case 14: return 32;                      /* SM_CXCURSOR */
    case 15: return 19;                               /* SM_CYMENU */
    case 19: return 1;                                /* SM_MOUSEPRESENT */
    case 23: return 0;                                /* SM_SWAPBUTTON */
    case 32: case 33: return 4;                       /* SM_CXFRAME */
    case 34: case 35: return 1;                       /* SM_CXMINTRACK */
    case 36: case 37: return 4;                       /* SM_CXDOUBLECLK */
    case 43: return 3;                                /* SM_CMOUSEBUTTONS */
    case 59: case 60: return sw > sh ? sw : sh;       /* SM_CXMAXTRACK */
    case 67: return 0;                                /* SM_CLEANBOOT */
    case 68: case 69: return 4;                       /* SM_CXDRAG */
    case 75: return 1;                                /* SM_MOUSEWHEELPRESENT */
    case 92: return 4;                                /* SM_CXPADDEDBORDER */
    case 94: return 0;                                /* SM_DIGITIZER */
    case 95: return 0;                                /* 95: none */
    case 0x1000: return 0;                            /* SM_REMOTESESSION */
    case 0x2003: return 0;                            /* SM_CONVERTIBLESLATEMODE */
    }
    return 0;
}
BOOL w64_SystemParametersInfoW(UINT action, UINT up, void *pv, UINT win) {
    (void)up; (void)win;
    int sw, sh; u32_screen_size(&sw, &sh);
    switch (action) {
    case 0x0030: if (pv) *(RECT *)pv = (RECT){ 0, 0, sw, sh }; return TRUE;       /* SPI_GETWORKAREA */
    case 0x0032: case 0x0034: case 0x003A: {                                      /* FILTERKEYS, TOGGLEKEYS, STICKYKEYS */
        if (!pv) return FALSE;
        uint32_t cb; memcpy(&cb, pv, 4); if (cb > 4 && cb <= 64) memset((uint8_t *)pv + 4, 0, cb - 4);
        return TRUE;
    }
    case 0x0070: if (pv) *(int *)pv = 10; return TRUE;                            /* SPI_GETMOUSESPEED */
    case 0x0068: if (pv) *(UINT *)pv = 3; return TRUE;                            /* SPI_GETWHEELSCROLLLINES */
    case 0x0010: if (pv) *(BOOL *)pv = FALSE; return TRUE;                        /* SPI_GETSCREENSAVEACTIVE */
    case 0x0024: if (pv) *(BOOL *)pv = FALSE; return TRUE;                        /* SPI_GETDRAGFULLWINDOWS */
    case 0x0026: if (pv) *(BOOL *)pv = FALSE; return TRUE;                        /* SPI_GETNONCLIENTMETRICS-ish: nothing */
    }
    if (action & 1) return TRUE;   /* SPI_SET*: accepted */
    if (pv && up > 0 && up <= 4096) memset(pv, 0, up);
    return TRUE;
}
BOOL w64_IntersectRect(RECT *d, const RECT *a, const RECT *b) {
    if (!d || !a || !b) return FALSE;
    RECT r = { a->left > b->left ? a->left : b->left, a->top > b->top ? a->top : b->top,
               a->right < b->right ? a->right : b->right, a->bottom < b->bottom ? a->bottom : b->bottom };
    if (r.left >= r.right || r.top >= r.bottom) { *d = (RECT){0, 0, 0, 0}; return FALSE; }
    *d = r; return TRUE;
}

/* ------------------------------------------------------------- cursor */
static int g_cursor_count;
static uint64_t g_cursor_h = 0x10003;
uint64_t w64_SetCursor(uint64_t c) { uint64_t o = g_cursor_h; g_cursor_h = c; return o; }
int w64_ShowCursor(BOOL show) { g_cursor_count += show ? 1 : -1; return g_cursor_count; }
BOOL w64_GetCursorPos(POINT *p) {
    if (!p) return FALSE;
    Wnd *w = wnd_get((HWND)(uintptr_t)g_main);
    p->x = g_cursor.x + (w ? w->x : 0); p->y = g_cursor.y + (w ? w->y : 0);
    return TRUE;
}
BOOL w64_SetCursorPos(int x, int y) {
    Wnd *w = wnd_get((HWND)(uintptr_t)g_main);
    g_cursor.x = x - (w ? w->x : 0); g_cursor.y = y - (w ? w->y : 0);
    return TRUE;
}
/* The game reads the mouse position every frame with GetPhysicalCursorPos into an uninitialised stack
 * POINT and does not check the result (f_141CDE250). The old stub returned 0 without writing it, so the
 * game saw a "mouse" jumping around (stack garbage) and switched its button prompts to keyboard/mouse
 * right after each controller press (0.1.33-0.1.36). No DPI scaling here: physical = logical. */
BOOL w64_GetPhysicalCursorPos(POINT *p) { return w64_GetCursorPos(p); }
BOOL w64_SetPhysicalCursorPos(int x, int y) { return w64_SetCursorPos(x, y); }
BOOL w64_TrackMouseEvent(void *tme) { return tme != NULL; }
uint64_t w64_LoadCursorW(uint64_t hinst, LPCWSTR id) { (void)hinst; return 0x10003 + ((uintptr_t)id & 0xFFFF); }
/* message boxes: logged; the button a non-interactive user would want */
static int box(const char *text, const char *cap, UINT type) {
    w64_log("user32: MessageBox \"%s\": %s", cap ? cap : "", text ? text : "");
    /* 0.1.42: shown on screen (the user asked for the game's error popups, e.g. "crashed due to using
     * more video memory than your system can support"; before, the game just seemed to load forever).
     * Not the harmless start-up "No installed graphics card" one (SetupAPI has no display adapters). */
    if (text && !strstr(text, "No installed graphics card")) be_message_box(cap, text);
    switch (type & 0xF) {
    case 0: case 1: return 1;          /* MB_OK / OKCANCEL -> IDOK */
    case 2: return 5;                  /* ABORTRETRYIGNORE -> IDIGNORE */
    case 3: case 4: return 6;          /* YESNOCANCEL / YESNO -> IDYES */
    case 5: return 2;                  /* RETRYCANCEL -> IDCANCEL (no retry loops) */
    case 6: return 11;                 /* CANCELTRYCONTINUE -> IDCONTINUE */
    }
    return 1;
}
int w64_MessageBoxW(HWND h, LPCWSTR text, LPCWSTR cap, UINT type) {
    (void)h; char t[1024] = "", c[256] = "";
    if (text) w2u8(text, t, sizeof t);
    if (cap) w2u8(cap, c, sizeof c);
    return box(t, c, type);
}
int w64_MessageBoxA(HWND h, LPCSTR text, LPCSTR cap, UINT type) { (void)h; return box(text, cap, type); }

/* ------------------------------------------------------------- GDI (no drawing; the game draws with D3D11) */
static uint64_t g_next_gdi = 0x01010000;
uint64_t w64_GetDC(HWND h) { (void)h; return 0x01000001; }
int w64_ReleaseDC(HWND h, uint64_t dc) { (void)h; (void)dc; return 1; }
/* PAINTSTRUCT: hdc, fErase, rcPaint, fRestore, fIncUpdate, rgbReserved[32] (72 bytes) */
uint64_t w64_BeginPaint(HWND h, uint8_t *ps) {
    Wnd *w = wnd_get(h); if (!ps) return 0;
    memset(ps, 0, 72); uint64_t dc = 0x01000001; memcpy(ps, &dc, 8);
    if (w) { RECT r = { 0, 0, w->w, w->h_ }; memcpy(ps + 12, &r, 16); }
    return dc;
}
BOOL w64_EndPaint(HWND h, const void *ps) { (void)h; (void)ps; return TRUE; }
int w64_GetDeviceCaps(uint64_t dc, int i) {
    (void)dc; int sw, sh; u32_screen_size(&sw, &sh);
    switch (i) {
    case 8: case 118: return sw;          /* HORZRES, DESKTOPHORZRES */
    case 10: case 117: return sh;         /* VERTRES, DESKTOPVERTRES */
    case 12: return 32;                   /* BITSPIXEL */
    case 14: return 1;                    /* PLANES */
    case 88: case 90: return 96;          /* LOGPIXELSX/Y */
    case 116: return 60;                  /* VREFRESH */
    case 4: return 344; case 6: return 194;   /* HORZSIZE/VERTSIZE in mm (a 15.6" panel) */
    }
    return 0;
}
uint64_t w64_CreateCompatibleDC(uint64_t dc) { (void)dc; return __atomic_add_fetch(&g_next_gdi, 1, __ATOMIC_RELAXED); }
uint64_t w64_CreateCompatibleBitmap(uint64_t dc, int w, int h) { (void)dc; (void)w; (void)h; return __atomic_add_fetch(&g_next_gdi, 1, __ATOMIC_RELAXED); }
uint64_t w64_SelectObject(uint64_t dc, uint64_t o) { (void)dc; return o ? 0x01020001 : 0; }
BOOL w64_DeleteObject(uint64_t o) { return o != 0; }
BOOL w64_DeleteDC(uint64_t dc) { return dc != 0; }
int w64_SetBkMode(uint64_t dc, int m) { (void)dc; (void)m; return 2; }   /* previous: OPAQUE */
DWORD w64_SetTextColor(uint64_t dc, DWORD c) { (void)dc; (void)c; return 0; }
int w64_SetStretchBltMode(uint64_t dc, int m) { (void)dc; (void)m; return 1; }
BOOL w64_StretchBlt(uint64_t a, int b, int c, int d, int e, uint64_t f, int g, int h, int i, int j, DWORD k) {
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; (void)g; (void)h; (void)i; (void)j; (void)k; return TRUE;
}
int w64_GetObjectW(uint64_t o, int n, void *out) { (void)o; if (out && n > 0) memset(out, 0, (size_t)n); return 0; }
uint64_t w64_GetStockObject(int i) { return 0x01030000u + (uint64_t)(i & 0xFF); }


/* ------------------------------------------------------------- window state the stubs can't fake */
/* Window properties: games often keep their object pointer here and read it back in the window procedure. */
static void prop_key(LPCSTR name, char *out, size_t n) {
    if ((uintptr_t)name < 0x10000) snprintf(out, n, "#%u", (unsigned)(uintptr_t)name);
    else snprintf(out, n, "%s", name);
}
BOOL w64_SetPropA(HWND h, LPCSTR name, uint64_t val) {
    Wnd *w = wnd_get(h); if (!w || !name) { w64_set_last_error(ERROR_INVALID_WINDOW_HANDLE); return FALSE; }
    char k[48]; prop_key(name, k, sizeof k);
    pthread_mutex_lock(&g_lock);
    int i = 0; for (; i < w->nprop && strcasecmp(w->prop[i].name, k); i++) {}
    if (i == w->nprop) { if (w->nprop == 8) { pthread_mutex_unlock(&g_lock); w64_set_last_error(8); return FALSE; } w->nprop++; snprintf(w->prop[i].name, sizeof w->prop[i].name, "%s", k); }
    w->prop[i].val = val;
    pthread_mutex_unlock(&g_lock);
    return TRUE;
}
uint64_t w64_GetPropA(HWND h, LPCSTR name) {
    Wnd *w = wnd_get(h); if (!w || !name) return 0;
    char k[48]; prop_key(name, k, sizeof k);
    uint64_t v = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < w->nprop; i++) if (!strcasecmp(w->prop[i].name, k)) { v = w->prop[i].val; break; }
    pthread_mutex_unlock(&g_lock);
    return v;
}
BOOL w64_SetWindowTextA(HWND h, LPCSTR t) {
    Wnd *w = wnd_get(h); if (!w) { w64_set_last_error(ERROR_INVALID_WINDOW_HANDLE); return FALSE; }
    snprintf(w->title, sizeof w->title, "%s", t ? t : "");
    if (w->be) be_window_title(w->be, w->title);
    return TRUE;
}
BOOL w64_SetWindowTextW(HWND h, LPCWSTR t) {
    char u[128] = ""; if (t) w2u8(t, u, sizeof u);
    return w64_SetWindowTextA(h, u);
}
int w64_GetWindowTextA(HWND h, char *buf, int n) {
    Wnd *w = wnd_get(h); if (!w || !buf || n <= 0) return 0;
    snprintf(buf, (size_t)n, "%s", w->title);
    return (int)strlen(buf);
}
/* top-level windows (or the children of one), in creation order; the callback is guest code */
static BOOL enum_windows(uint64_t parent, uint64_t proc, int64_t lp) {
    if (!proc) return FALSE;
    uint64_t list[64]; int n = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_nwnd; i++) {
        Wnd *w = &g_wnd[i];
        if (!w->alive || w->parent == HWND_MESSAGE_) continue;
        if (parent ? w->parent == parent : !w->parent) list[n++] = w->h;
    }
    pthread_mutex_unlock(&g_lock);
    for (int i = 0; i < n; i++) if (!guest_call4(proc, list[i], (uint64_t)lp, 0, 0)) break;
    return TRUE;
}
BOOL w64_EnumWindows(uint64_t proc, int64_t lp) { return enum_windows(0, proc, lp); }
BOOL w64_EnumChildWindows(HWND parent, uint64_t proc, int64_t lp) { return parent ? enum_windows((uint64_t)(uintptr_t)parent, proc, lp) : enum_windows(0, proc, lp); }
HWND w64_WindowFromPoint(uint64_t pt) { (void)pt; return (HWND)(uintptr_t)g_main; }   /* the game's window fills the screen */
HWND w64_SetActiveWindow(HWND h) {
    uint64_t old = g_active; Wnd *w = wnd_get(h);
    if (w) g_active = w->h;
    return (HWND)(uintptr_t)old;
}
/* CURSORINFO: cbSize, flags, hCursor, ptScreenPos (24 bytes) */
BOOL w64_GetCursorInfo(uint8_t *ci) {
    if (!ci) return FALSE;
    uint32_t fl = g_cursor_count >= 0 ? 1u : 0u;      /* CURSOR_SHOWING */
    POINT p; w64_GetCursorPos(&p);
    memcpy(ci + 4, &fl, 4); memcpy(ci + 8, &g_cursor_h, 8); memcpy(ci + 16, &p, 8);
    return TRUE;
}
/* LASTINPUTINFO: cbSize, dwTime */
BOOL w64_GetLastInputInfo(uint8_t *li) { if (!li) return FALSE; uint32_t t = g_last_input ? g_last_input : be_ticks_ms(); memcpy(li + 4, &t, 4); return TRUE; }
BOOL w64_UnregisterClassW(LPCWSTR cls, uint64_t hinst) { (void)cls; (void)hinst; return TRUE; }
BOOL w64_EnableWindow(HWND h, BOOL en) { (void)h; (void)en; return FALSE; }   /* "was enabled" */
BOOL w64_InvalidateRect(HWND h, const RECT *r, BOOL erase) { (void)r; (void)erase; return wnd_get(h) != NULL || !h; }
static uint64_t g_next_icon = 0x00020000;
uint64_t w64_LoadIconW(uint64_t hinst, LPCWSTR id) { (void)hinst; (void)id; return __atomic_add_fetch(&g_next_icon, 1, __ATOMIC_RELAXED); }
uint64_t w64_LoadImageW(uint64_t hinst, LPCWSTR name, UINT type, int cx, int cy, UINT fl) {
    (void)hinst; (void)name; (void)type; (void)cx; (void)cy; (void)fl; return __atomic_add_fetch(&g_next_icon, 1, __ATOMIC_RELAXED);
}

/* ------------------------------------------------------------- tables */
#define U(fn) W64_SHIM("USER32.dll", fn)
#define G(fn) W64_SHIM("GDI32.dll", fn)
const W64Shim w64_user32_shims[] = {
    U(RegisterClassExW), U(CreateWindowExW), U(CreateWindowExA), U(DestroyWindow), U(ShowWindow), U(UpdateWindow),
    U(SetWindowPos), U(GetClientRect), U(GetWindowRect), U(AdjustWindowRect), U(AdjustWindowRectEx),
    U(ClientToScreen), U(ScreenToClient), U(IsWindow), U(IsWindowVisible), U(IsIconic), U(GetParent),
    U(GetFocus), U(SetFocus), U(GetForegroundWindow), U(SetForegroundWindow), U(GetActiveWindow), U(GetDesktopWindow),
    U(GetWindowThreadProcessId), U(GetWindowLongPtrW), U(SetWindowLongPtrW), U(GetWindowLongW), U(SetWindowLongW),
    U(GetWindowInfo),
    U(PeekMessageW), U(PeekMessageA), U(GetMessageW), U(WaitMessage), U(TranslateMessage), U(DispatchMessageW), U(DispatchMessageA),
    U(PostMessageW), U(PostMessageA), U(PostThreadMessageW), U(PostQuitMessage), U(SendMessageW), U(SendMessageA),
    U(CallWindowProcW), U(DefWindowProcW), U(DefWindowProcA), U(RegisterWindowMessageW), U(SetTimer), U(KillTimer),
    U(MonitorFromWindow), U(MonitorFromPoint), U(MonitorFromRect), U(GetMonitorInfoW), U(GetMonitorInfoA), U(EnumDisplayMonitors),
    U(EnumDisplaySettingsW), U(EnumDisplayDevicesW), U(GetSystemMetrics), U(SystemParametersInfoW), U(IntersectRect),
    U(GetKeyState), U(GetAsyncKeyState), U(MapVirtualKeyW), U(GetKeyNameTextW), U(GetKeyboardLayoutNameW), U(GetKeyboardLayout),
    U(SetCursor), U(ShowCursor), U(GetCursorPos), U(SetCursorPos), U(GetPhysicalCursorPos), U(SetPhysicalCursorPos), U(TrackMouseEvent), U(LoadCursorW),
    U(MessageBoxW), U(MessageBoxA), U(GetDC), U(ReleaseDC), U(BeginPaint), U(EndPaint),
    U(SetPropA), U(GetPropA), U(SetWindowTextA), U(SetWindowTextW), U(GetWindowTextA), U(EnumWindows), U(EnumChildWindows),
    U(WindowFromPoint), U(SetActiveWindow), U(GetCursorInfo), U(GetLastInputInfo), U(UnregisterClassW), U(EnableWindow),
    U(InvalidateRect), U(LoadIconW), U(LoadImageW),
    { NULL, NULL, NULL }
};
const W64Shim w64_gdi32_shims[] = {
    G(GetDeviceCaps), G(CreateCompatibleDC), G(CreateCompatibleBitmap), G(SelectObject), G(DeleteObject), G(DeleteDC),
    G(SetBkMode), G(SetTextColor), G(SetStretchBltMode), G(StretchBlt), G(GetObjectW), G(GetStockObject),
    { NULL, NULL, NULL }
};
static void __attribute__((constructor(21))) reg(void) {
    if (!rt64_register_shims) return;
    rt64_register_shims(w64_user32_shims, 20);
    rt64_register_shims(w64_gdi32_shims, 20);
}
