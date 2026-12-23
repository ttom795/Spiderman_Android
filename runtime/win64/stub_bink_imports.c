/* Imports of the recompiled bink2w64.dll that the game exe itself does not use.
 *
 * Bink's statically linked CRT (ANSI locale helpers, SetHandleCount), its window lookups
 * (to find the game window for its sound output) and its waveOut fallback audio. There is
 * no waveOut device here: waveOutOpen fails, so Bink plays with no sound (or with the
 * sound system the game gave it with BinkSetSoundSystem). */
#include "win64_shim.h"
#include "rt64.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint32_t UINT;

/* ---- user32: the window lookups go to the W versions (no ANSI difference for these indices) */
LONG w64_GetWindowLongW(HWND h, int i);
int64_t w64_GetWindowLongPtrW(HWND h, int i);
static LONG w64_GetWindowLongA(HWND h, int i) { return w64_GetWindowLongW(h, i); }
static int64_t w64_GetWindowLongPtrA(HWND h, int i) { return w64_GetWindowLongPtrW(h, i); }
static HWND w64_GetTopWindow(HWND h) { (void)h; return NULL; }
static HWND w64_GetWindow(HWND h, UINT cmd) { (void)h; (void)cmd; return NULL; }   /* no sibling/owner windows */

/* ---- kernel32: ANSI locale helpers for the CRT (single-byte, the C locale) */
#define CT_CTYPE1 1u
#define C1_UPPER 0x1u
#define C1_LOWER 0x2u
#define C1_DIGIT 0x4u
#define C1_SPACE 0x8u
#define C1_PUNCT 0x10u
#define C1_CNTRL 0x20u
#define C1_BLANK 0x40u
#define C1_XDIGIT 0x80u
#define C1_ALPHA 0x100u
static BOOL w64_GetStringTypeA(DWORD lcid, DWORD type, const char *src, int n, uint16_t *out) {
    (void)lcid;
    if (!src || !out || type != CT_CTYPE1) return FALSE;
    if (n < 0) n = (int)strlen(src) + 1;
    for (int i = 0; i < n; i++) {
        unsigned char ch = (unsigned char)src[i]; uint16_t f = 0;
        if (ch < 0x80) {
            if (isupper(ch)) f |= C1_UPPER | C1_ALPHA;
            if (islower(ch)) f |= C1_LOWER | C1_ALPHA;
            if (isdigit(ch)) f |= C1_DIGIT;
            if (isspace(ch)) f |= C1_SPACE;
            if (ispunct(ch)) f |= C1_PUNCT;
            if (iscntrl(ch)) f |= C1_CNTRL;
            if (ch == ' ' || ch == '\t') f |= C1_BLANK;
            if (isxdigit(ch)) f |= C1_XDIGIT;
        }
        out[i] = f;
    }
    return TRUE;
}
#define LCMAP_LOWERCASE 0x100u
#define LCMAP_UPPERCASE 0x200u
static int w64_LCMapStringA(DWORD lcid, DWORD flags, const char *src, int n, char *dst, int dn) {
    (void)lcid;
    if (!src) return 0;
    if (n < 0) n = (int)strlen(src) + 1;
    if (!dn) return n;                                  /* size query */
    if (dn < n) { w64_set_last_error(122 /* ERROR_INSUFFICIENT_BUFFER */); return 0; }
    for (int i = 0; i < n; i++) {
        unsigned char ch = (unsigned char)src[i];
        dst[i] = (char)((flags & LCMAP_UPPERCASE) ? toupper(ch) : (flags & LCMAP_LOWERCASE) ? tolower(ch) : ch);
    }
    return n;
}
static UINT copy_dir(const char *d, char *buf, UINT n) {
    UINT len = (UINT)strlen(d);
    if (!buf || n <= len) return len + 1;
    memcpy(buf, d, len + 1);
    return len;
}
static UINT w64_GetWindowsDirectoryA(char *buf, UINT n) { return copy_dir("C:\\Windows", buf, n); }
static UINT w64_GetSystemDirectoryA(char *buf, UINT n) { return copy_dir("C:\\Windows\\System32", buf, n); }
static UINT w64_SetHandleCount(UINT n) { return n; }

/* ---- winmm waveOut: no device */
#define MMSYSERR_INVALHANDLE 5u
#define MMSYSERR_NODRIVER 6u
static UINT w64_waveOutOpen(void *out, UINT dev, const void *fmt, uintptr_t cb, uintptr_t inst, DWORD fl) {
    (void)dev; (void)fmt; (void)cb; (void)inst; (void)fl;
    if (out) *(void **)out = NULL;
    W64_ONCE("waveOutOpen -> MMSYSERR_NODRIVER (no waveOut device)");
    return MMSYSERR_NODRIVER;
}
static UINT w64_waveOutInvalid(void) { return MMSYSERR_INVALHANDLE; }

#define F(dll, name, fn) { dll, name, (W64Fn)fn }
const W64Shim w64_bink_import_shims[] = {
    F("USER32.dll", "GetWindowLongA", w64_GetWindowLongA), F("USER32.dll", "GetWindowLongPtrA", w64_GetWindowLongPtrA),
    F("USER32.dll", "GetTopWindow", w64_GetTopWindow), F("USER32.dll", "GetWindow", w64_GetWindow),
    F("KERNEL32.dll", "GetStringTypeA", w64_GetStringTypeA), F("KERNEL32.dll", "LCMapStringA", w64_LCMapStringA),
    F("KERNEL32.dll", "GetWindowsDirectoryA", w64_GetWindowsDirectoryA), F("KERNEL32.dll", "GetSystemDirectoryA", w64_GetSystemDirectoryA),
    F("KERNEL32.dll", "SetHandleCount", w64_SetHandleCount),
    F("WINMM.dll", "waveOutOpen", w64_waveOutOpen), F("WINMM.dll", "waveOutClose", w64_waveOutInvalid),
    F("WINMM.dll", "waveOutPause", w64_waveOutInvalid), F("WINMM.dll", "waveOutRestart", w64_waveOutInvalid),
    F("WINMM.dll", "waveOutReset", w64_waveOutInvalid), F("WINMM.dll", "waveOutSetVolume", w64_waveOutInvalid),
    F("WINMM.dll", "waveOutUnprepareHeader", w64_waveOutInvalid), F("WINMM.dll", "waveOutPrepareHeader", w64_waveOutInvalid),
    F("WINMM.dll", "waveOutWrite", w64_waveOutInvalid),
    { NULL, NULL, NULL }
};
static void __attribute__((constructor)) bink_imports_register(void) {
    rt64_register_shims(w64_bink_import_shims, RT64_PRIO_STUB);
}

/* ---- trace of the recompiled Bink's BinkOpen/BinkClose (modules.c hands these out from
 * GetProcAddress in place of the real exports): the log shows which videos the game opens. */
#define BINKFILEHANDLE 0x00800000u
#define BINKFROMMEMORY 0x04000000u   /* name is the start of the .bk2 data in memory */
static uint64_t rt64_bink_export(const char *name) {
    const RtGuestDll *g = rt64_guest_dll_named("bink2w64");
    return g ? rt64_guest_dll_export(g, name) : 0;
}
static uint64_t g_real_open, g_real_close, g_real_doframe;
/* per open video: decoded frames, so BinkClose can say how much of it played */
static struct { uint64_t h; uint32_t frames, w, hgt, total; } g_vid[8];
static int vid_slot(uint64_t h, int make) {
    for (int i = 0; i < 8; i++) if (g_vid[i].h == h) return i;
    if (make) for (int i = 0; i < 8; i++) if (!g_vid[i].h) { g_vid[i].h = h; g_vid[i].frames = 0; return i; }
    return -1;
}
static void *tr_BinkOpen(const char *name, uint32_t flags) {
    uint64_t a[2] = { (uint64_t)(uintptr_t)name, flags };
    /* 0.1.111-0.1.112 skipped the intro video here; TJ (0.1.112): black screen, the game waits for it. Removed. */
    uint64_t h = rt64_call_guest(g_real_open, 2, a);
    if (flags & BINKFROMMEMORY) rt64_log("bink: BinkOpen(from memory %p, flags %#x) -> %#llx", (void *)name, flags, (unsigned long long)h);
    else if (flags & BINKFILEHANDLE) rt64_log("bink: BinkOpen(file handle %p, flags %#x) -> %#llx", (void *)name, flags, (unsigned long long)h);
    else rt64_log("bink: BinkOpen(\"%s\", flags %#x) -> %#llx", name ? name : "(null)", flags, (unsigned long long)h);
    if (h) {
        const uint32_t *b = (const uint32_t *)(uintptr_t)h;
        rt64_log("bink:   %ux%u, %u frames, %u/%u fps", b[0], b[1], b[2], b[5], b[6]);
        int i = vid_slot(h, 1);
        if (i >= 0) { g_vid[i].w = b[0]; g_vid[i].hgt = b[1]; g_vid[i].total = b[2]; }
    } else {
        uint64_t ge = rt64_bink_export("BinkGetError");
        const char *e = ge ? (const char *)(uintptr_t)rt64_call_guest(ge, 0, NULL) : NULL;
        rt64_log("bink:   open failed: %s", e ? e : "(no error text)");
    }
    return (void *)(uintptr_t)h;
}
static int32_t tr_BinkDoFrame(void *h) {
    uint64_t a[1] = { (uint64_t)(uintptr_t)h };
    int32_t r = (int32_t)rt64_call_guest(g_real_doframe, 1, a);
    int i = vid_slot((uint64_t)(uintptr_t)h, 0);
    if (i >= 0) {
        uint32_t n = ++g_vid[i].frames;
        if (n == 1 || n == 30 || n % 300 == 0) rt64_log("bink: %p decoded frame %u of %u", h, n, g_vid[i].total);
    }
    return r;
}
static void tr_BinkClose(void *h) {
    uint64_t a[1] = { (uint64_t)(uintptr_t)h };
    int i = vid_slot((uint64_t)(uintptr_t)h, 0);
    if (i >= 0) { rt64_log("bink: BinkClose(%p) after %u of %u frames", h, g_vid[i].frames, g_vid[i].total); g_vid[i].h = 0; }
    else rt64_log("bink: BinkClose(%p)", h);
    rt64_call_guest(g_real_close, 1, a);
}
static const W64Shim bink_trace_shims[] = {
    { "bink_trace", "BinkOpen", (W64Fn)tr_BinkOpen }, { "bink_trace", "BinkClose", (W64Fn)tr_BinkClose },
    { "bink_trace", "BinkDoFrame", (W64Fn)tr_BinkDoFrame }, { NULL, NULL, NULL }
};
static void __attribute__((constructor)) bink_trace_register(void) { rt64_register_shims(bink_trace_shims, RT64_PRIO_REAL); }
uint64_t rt64_bink_trace(const char *name, uint64_t real) {
    if (!real || (uintptr_t)name < 0x10000) return real;
    if (!strcmp(name, "BinkOpen")) { g_real_open = real; return rt64_thunk_of("bink_trace", "BinkOpen"); }
    if (!strcmp(name, "BinkClose")) { g_real_close = real; return rt64_thunk_of("bink_trace", "BinkClose"); }
    if (!strcmp(name, "BinkDoFrame")) { g_real_doframe = real; return rt64_thunk_of("bink_trace", "BinkDoFrame"); }
    return real;
}
