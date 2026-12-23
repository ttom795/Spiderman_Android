/* Core process shims (RT64_PRIO_CORE) and development fallbacks (RT64_PRIO_FALLBACK).
 *
 * The fallbacks give the host start-up run just enough behaviour to progress
 * before the kernel32 module (runtime/win64/k32_*.c, RT64_PRIO_REAL) provides
 * the real thing; any real table replaces them automatically. They are
 * single-thread-correct only (start-up runs on one thread). */
#include "core_int.h"
#include <time.h>
#include <unistd.h>
#include <ctype.h>

/* ------------------------------------------------------------ core */
static BOOL c_IsProcessorFeaturePresent(DWORD f) {
    switch (f) {
    case 6: case 10: case 13: case 17: case 36: return TRUE;      /* XMMI, XMMI64, SSE3, NX, SSSE3 */
    case 37: return TRUE;                                       /* SSE4_1 */
    case 23: return TRUE;                                       /* FASTFAIL */
    case 38: case 39: case 40: return FALSE;                    /* SSE4_2, AVX, AVX2 */
    default: return FALSE;
    }
}
static BOOL c_IsDebuggerPresent(void) { return FALSE; }
static void c_OutputDebugStringA(LPCSTR s) { if (s) rt64_log("OutputDebugString: %s", s); }
static void c_OutputDebugStringW(LPCWSTR w) { char b[1024]; rt64_w2a(w, b, sizeof b); rt64_log("OutputDebugString: %s", b); }
static uint64_t c_EncodePointer(uint64_t p) { return p ^ 0x5A5A5A5A5A5A5A5Aull; }
static uint64_t c_DecodePointer(uint64_t p) { return p ^ 0x5A5A5A5A5A5A5A5Aull; }
static void c_InitializeSListHead(uint64_t *h) { h[0] = h[1] = 0; }
/* SLIST: 16-byte header {Alignment(depth|seq), Region(next)}: start-up only needs push/pop correctness */
static uint64_t c_InterlockedPushEntrySList(uint64_t *h, uint64_t *e) {
    uint64_t old;
    do { old = __atomic_load_n(&h[1], __ATOMIC_ACQUIRE); e[0] = old; }
    while (!__atomic_compare_exchange_n(&h[1], &old, (uint64_t)(uintptr_t)e, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    __atomic_add_fetch(&h[0], 1, __ATOMIC_RELAXED);
    return old;
}
static uint64_t c_InterlockedPopEntrySList(uint64_t *h) {
    uint64_t old, nx;
    do { old = __atomic_load_n(&h[1], __ATOMIC_ACQUIRE); if (!old) return 0; nx = M64(old); }
    while (!__atomic_compare_exchange_n(&h[1], &old, nx, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    __atomic_sub_fetch(&h[0], 1, __ATOMIC_RELAXED);
    return old;
}
static uint64_t c_InterlockedFlushSList(uint64_t *h) { h[0] = 0; return __atomic_exchange_n(&h[1], 0, __ATOMIC_ACQ_REL); }
static uint16_t c_QueryDepthSList(uint64_t *h) { return (uint16_t)h[0]; }
static void c_RaiseFailFastException(void *rec, void *ctx, DWORD fl) { (void)rec; (void)ctx; rt64_log("RaiseFailFastException(flags %u)", fl); rt64_dump_trace(); _exit(RT64_EXIT_TRAP); }

const W64Shim rt64_core_shims[] = {
#define S(n) { "KERNEL32.dll", #n, (W64Fn)c_##n }
    S(IsProcessorFeaturePresent), S(IsDebuggerPresent), S(OutputDebugStringA), S(OutputDebugStringW),
    S(EncodePointer), S(DecodePointer), S(InitializeSListHead), S(InterlockedPushEntrySList),
    S(InterlockedPopEntrySList), S(InterlockedFlushSList), S(QueryDepthSList), S(RaiseFailFastException),
    { "ntdll.dll", "RtlInitializeSListHead", (W64Fn)c_InitializeSListHead },
    { "ntdll.dll", "RtlInterlockedPushEntrySList", (W64Fn)c_InterlockedPushEntrySList },
    { "ntdll.dll", "RtlInterlockedPopEntrySList", (W64Fn)c_InterlockedPopEntrySList },
    { "ntdll.dll", "RtlInterlockedFlushSList", (W64Fn)c_InterlockedFlushSList },
#undef S
    { NULL, NULL, NULL }
};

/* ------------------------------------------------------------ fallbacks */
static uint64_t now_100ns_epoch(void) {
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 10000000ull + (uint64_t)ts.tv_nsec / 100 + 116444736000000000ull;
}
static void f_GetSystemTimeAsFileTime(uint64_t *ft) { *ft = now_100ns_epoch(); }
static void f_GetSystemTimePreciseAsFileTime(uint64_t *ft) { *ft = now_100ns_epoch(); }
uint64_t rt64_mono_ns(void);
uint64_t rt64_game_ns(int kind, const void *site);   /* dispatch.c: the shared clock (0.1.140) */
static BOOL f_QueryPerformanceCounter(int64_t *v) { *v = (int64_t)(rt64_game_ns(1, v) / 100); return TRUE; }
static BOOL f_QueryPerformanceFrequency(int64_t *v) { *v = 10000000; return TRUE; }
static DWORD f_GetTickCount(void) { return (DWORD)(rt64_game_ns(2, __builtin_return_address(0)) / 1000000); }
static uint64_t f_GetTickCount64(void) { return rt64_game_ns(2, __builtin_return_address(0)) / 1000000; }
static void f_Sleep(DWORD ms) { usleep(ms * 1000u); }

/* command line and environment */
static WCHAR g_cmdw[256]; static char g_cmda[256];
static void cmd_init(void) {
    if (g_cmda[0]) return;
    snprintf(g_cmda, sizeof g_cmda, "\"%s\" -nolauncher", RT64_GUEST_EXE_PATH);
    rt64_a2w(g_cmda, g_cmdw, 256);
}
static LPCWSTR f_GetCommandLineW(void) { cmd_init(); return g_cmdw; }
static LPCSTR f_GetCommandLineA(void) { cmd_init(); return g_cmda; }
static WCHAR *f_GetEnvironmentStringsW(void) {
    static const char *const ENV[] = { "SystemRoot=C:\\Windows", "USERPROFILE=C:\\Users\\Player",
        "LOCALAPPDATA=C:\\Users\\Player\\AppData\\Local", "APPDATA=C:\\Users\\Player\\AppData\\Roaming",
        "TEMP=C:\\Users\\Player\\AppData\\Local\\Temp", "TMP=C:\\Users\\Player\\AppData\\Local\\Temp",
        "NUMBER_OF_PROCESSORS=4", "OS=Windows_NT", NULL };
    WCHAR *b = rt64_heap_alloc(NULL, 8, 4096), *p = b;
    for (int i = 0; ENV[i]; i++) p += rt64_a2w(ENV[i], p, 512) + 1;
    *p = 0;
    return b;
}
static BOOL f_FreeEnvironmentStringsW(WCHAR *p) { rt64_heap_free(NULL, p); return TRUE; }
static DWORD f_GetEnvironmentVariableW(LPCWSTR n, WCHAR *buf, DWORD sz) { (void)n; (void)buf; (void)sz; w64_set_last_error(203); return 0; }
static DWORD f_GetEnvironmentVariableA(LPCSTR n, char *buf, DWORD sz) { (void)n; (void)buf; (void)sz; w64_set_last_error(203); return 0; }
static BOOL f_SetEnvironmentVariableW(LPCWSTR n, LPCWSTR v) { (void)n; (void)v; return TRUE; }
static BOOL f_SetEnvironmentVariableA(LPCSTR n, LPCSTR v) { (void)n; (void)v; return TRUE; }

/* STARTUPINFOW (104 bytes): cb, then zeros */
static void f_GetStartupInfoW(uint8_t *si) { memset(si, 0, 104); *(uint32_t *)si = 104; }
static void f_GetStartupInfoA(uint8_t *si) { memset(si, 0, 104); *(uint32_t *)si = 104; }

/* standard handles and files: minimal so the CRT's stdio init passes */
#define STD_IN  ((HANDLE)(intptr_t)0x10)
#define STD_OUT ((HANDLE)(intptr_t)0x14)
#define STD_ERR ((HANDLE)(intptr_t)0x18)
static HANDLE f_GetStdHandle(DWORD n) {
    switch ((int32_t)n) { case -10: return STD_IN; case -11: return STD_OUT; case -12: return STD_ERR; }
    return (HANDLE)(intptr_t)-1;
}
static DWORD f_GetFileType(HANDLE h) { return (h == STD_IN || h == STD_OUT || h == STD_ERR) ? 2 /* CHAR */ : 0; }
static BOOL f_WriteFile(HANDLE h, const void *b, DWORD n, DWORD *w, void *ov) {
    (void)ov;
    if (h == STD_OUT || h == STD_ERR) { rt64_log("guest stdout: %.*s", (int)n, (const char *)b); if (w) *w = n; return TRUE; }
    w64_set_last_error(6); return FALSE;
}
static BOOL f_CloseHandle(HANDLE h) { (void)h; return TRUE; }
static BOOL f_SetStdHandle(DWORD n, HANDLE h) { (void)n; (void)h; return TRUE; }

/* code pages: UTF-8 / Latin-1 only (the CRT asks for the ANSI code page) */
static DWORD f_GetACP(void) { return 1252; }
static DWORD f_GetOEMCP(void) { return 437; }
static BOOL f_IsValidCodePage(DWORD cp) { return cp == 1252 || cp == 437 || cp == 65001 || cp == 20127; }
static BOOL f_AreFileApisANSI(void) { return TRUE; }
/* CPINFO {MaxCharSize, DefaultChar[2], LeadByte[12]} */
static BOOL f_GetCPInfo(DWORD cp, uint8_t *ci) { memset(ci, 0, 20); *(uint32_t *)ci = cp == 65001 ? 4 : 1; ci[4] = '?'; return TRUE; }
static int f_MultiByteToWideChar(DWORD cp, DWORD fl, LPCSTR s, int n, WCHAR *w, int wn) {
    (void)fl;
    if (!s) return 0;
    size_t len = n < 0 ? strlen(s) + 1 : (size_t)n;
    WCHAR tmp[8192]; size_t k = 0;
    for (size_t i = 0; i < len && k < 8192;) {
        unsigned c = (unsigned char)s[i++];
        if (cp == 65001 && c >= 0xC0) {
            int extra = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : 1; c &= 0x3F >> extra;
            while (extra-- && i < len) c = c << 6 | ((unsigned char)s[i++] & 0x3F);
            if (c > 0xFFFF) { c -= 0x10000; tmp[k++] = (WCHAR)(0xD800 | c >> 10); c = 0xDC00 | (c & 0x3FF); }
        }
        tmp[k++] = (WCHAR)c;
    }
    if (!wn) return (int)k;
    if ((int)k > wn) { w64_set_last_error(122); return 0; }
    memcpy(w, tmp, k * 2); return (int)k;
}
static int f_WideCharToMultiByte(DWORD cp, DWORD fl, LPCWSTR w, int n, char *s, int sn, LPCSTR def, BOOL *used) {
    (void)fl; (void)def; if (used) *used = FALSE;
    if (!w) return 0;
    size_t len = n < 0 ? rt64_wlen(w) + 1 : (size_t)n;
    char tmp[16384]; size_t k = 0;
    for (size_t i = 0; i < len && k + 4 < sizeof tmp; i++) {
        unsigned c = w[i];
        if (cp != 65001) { tmp[k++] = c < 256 ? (char)c : '?'; continue; }
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < len) { c = 0x10000 + ((c - 0xD800) << 10) + (w[++i] - 0xDC00); }
        if (c < 0x80) tmp[k++] = (char)c;
        else if (c < 0x800) { tmp[k++] = (char)(0xC0 | c >> 6); tmp[k++] = (char)(0x80 | (c & 63)); }
        else if (c < 0x10000) { tmp[k++] = (char)(0xE0 | c >> 12); tmp[k++] = (char)(0x80 | (c >> 6 & 63)); tmp[k++] = (char)(0x80 | (c & 63)); }
        else { tmp[k++] = (char)(0xF0 | c >> 18); tmp[k++] = (char)(0x80 | (c >> 12 & 63)); tmp[k++] = (char)(0x80 | (c >> 6 & 63)); tmp[k++] = (char)(0x80 | (c & 63)); }
    }
    if (!sn) return (int)k;
    if ((int)k > sn) { w64_set_last_error(122); return 0; }
    memcpy(s, tmp, k); return (int)k;
}
/* LCMapStringEx / GetStringTypeW: ASCII-correct (the CRT builds its ctype tables with them) */
static int f_LCMapStringEx(LPCWSTR loc, DWORD fl, LPCWSTR src, int n, WCHAR *dst, int dn, void *a, void *b, uint64_t c) {
    (void)loc; (void)a; (void)b; (void)c;
    size_t len = n < 0 ? rt64_wlen(src) + 1 : (size_t)n;
    if (!dn) return (int)len;
    if ((int)len > dn) { w64_set_last_error(122); return 0; }
    for (size_t i = 0; i < len; i++) {
        WCHAR ch = src[i];
        if ((fl & 0x100) && ch < 128) ch = (WCHAR)tolower(ch);            /* LCMAP_LOWERCASE */
        if ((fl & 0x200) && ch < 128) ch = (WCHAR)toupper(ch);            /* LCMAP_UPPERCASE */
        dst[i] = ch;
    }
    return (int)len;
}
static int f_LCMapStringW(DWORD lcid, DWORD fl, LPCWSTR src, int n, WCHAR *dst, int dn) { (void)lcid; return f_LCMapStringEx(NULL, fl, src, n, dst, dn, NULL, NULL, 0); }
static BOOL f_GetStringTypeW(DWORD type, LPCWSTR s, int n, uint16_t *out) {
    size_t len = n < 0 ? rt64_wlen(s) + 1 : (size_t)n;
    for (size_t i = 0; i < len; i++) {
        unsigned c = s[i]; uint16_t t = 0;
        if (type == 1 && c < 128) {                                   /* CT_CTYPE1 */
            if (isupper((int)c)) t |= 0x001; if (islower((int)c)) t |= 0x002; if (isdigit((int)c)) t |= 0x004;
            if (isspace((int)c)) t |= 0x008; if (ispunct((int)c)) t |= 0x010; if (iscntrl((int)c)) t |= 0x020;
            if (c == ' ' || c == '\t') t |= 0x040; if (isxdigit((int)c)) t |= 0x080; if (isalpha((int)c)) t |= 0x100;
            if (isprint((int)c) || c == ' ') t |= 0x200;
        } else if (type == 1 && c >= 0xC0 && c <= 0x24F) t = 0x100 | 0x200 | ((c < 0xE0) ? 1 : 2);
        out[i] = t;
    }
    return TRUE;
}
static DWORD f_GetUserDefaultLCID(void) { return 0x409; }
static int f_GetUserDefaultLocaleName(WCHAR *b, int n) { return (int)rt64_a2w("en-US", b, (size_t)n) + 1; }
static int f_GetLocaleInfoEx(LPCWSTR loc, DWORD t, WCHAR *b, int n) { (void)loc; (void)t; if (n && b) b[0] = 0; return 1; }
static BOOL f_IsValidLocaleName(LPCWSTR l) { (void)l; return TRUE; }
static int f_CompareStringOrdinal(LPCWSTR a, int an, LPCWSTR b, int bn, BOOL ic) {
    size_t la = an < 0 ? rt64_wlen(a) : (size_t)an, lb = bn < 0 ? rt64_wlen(b) : (size_t)bn;
    for (size_t i = 0; i < la && i < lb; i++) {
        unsigned x = a[i], y = b[i];
        if (ic) { if (x < 128) x = (unsigned)toupper((int)x); if (y < 128) y = (unsigned)toupper((int)y); }
        if (x != y) return x < y ? 1 : 3;
    }
    return la == lb ? 2 : la < lb ? 1 : 3;
}

/* critical sections: single-thread fallback (RTL_CRITICAL_SECTION is 40 bytes) */
static void f_InitializeCriticalSection(uint8_t *cs) { memset(cs, 0, 40); *(int32_t *)(cs + 8) = -1; }
static BOOL f_InitializeCriticalSectionAndSpinCount(uint8_t *cs, DWORD n) { (void)n; f_InitializeCriticalSection(cs); return TRUE; }
static BOOL f_InitializeCriticalSectionEx(uint8_t *cs, DWORD n, DWORD fl) { (void)n; (void)fl; f_InitializeCriticalSection(cs); return TRUE; }
static void f_EnterCriticalSection(uint8_t *cs) { (*(int32_t *)(cs + 12))++; }
static BOOL f_TryEnterCriticalSection(uint8_t *cs) { (*(int32_t *)(cs + 12))++; return TRUE; }
static void f_LeaveCriticalSection(uint8_t *cs) { (*(int32_t *)(cs + 12))--; }
static void f_DeleteCriticalSection(uint8_t *cs) { (void)cs; }
static void f_InitializeSRWLock(uint64_t *l) { *l = 0; }
static void f_AcquireSRWLockExclusive(uint64_t *l) { (void)l; }
static void f_ReleaseSRWLockExclusive(uint64_t *l) { (void)l; }
static void f_AcquireSRWLockShared(uint64_t *l) { (void)l; }
static void f_ReleaseSRWLockShared(uint64_t *l) { (void)l; }
static BOOL f_InitOnceExecuteOnce(uint64_t *once, uint64_t fn, uint64_t param, uint64_t *ctx) {
    if (*once == 2) return TRUE;
    uint64_t a[3] = { (uint64_t)(uintptr_t)once, param, (uint64_t)(uintptr_t)ctx };
    BOOL r = (BOOL)rt64_call_guest(fn, 3, a);
    if (r) *once = 2;
    return r;
}

static uint64_t f_SetUnhandledExceptionFilter(uint64_t f) { static uint64_t cur; uint64_t o = cur; cur = f; return o; }
static LONG f_UnhandledExceptionFilter(void *e) { (void)e; rt64_log("UnhandledExceptionFilter"); rt64_dump_trace(); return 1; }
static DWORD f_SetErrorMode(DWORD m) { (void)m; return 0; }

const W64Shim rt64_fallback_shims[] = {
#define S(n) { "KERNEL32.dll", #n, (W64Fn)f_##n }
    S(GetSystemTimeAsFileTime), S(GetSystemTimePreciseAsFileTime), S(QueryPerformanceCounter),
    S(QueryPerformanceFrequency), S(GetTickCount), S(GetTickCount64), S(Sleep),
    S(GetCommandLineW), S(GetCommandLineA), S(GetEnvironmentStringsW), S(FreeEnvironmentStringsW),
    S(GetEnvironmentVariableW), S(GetEnvironmentVariableA), S(SetEnvironmentVariableW), S(SetEnvironmentVariableA),
    S(GetStartupInfoW), S(GetStartupInfoA), S(GetStdHandle), S(GetFileType), S(WriteFile), S(CloseHandle), S(SetStdHandle),
    S(GetACP), S(GetOEMCP), S(IsValidCodePage), S(AreFileApisANSI), S(GetCPInfo),
    S(MultiByteToWideChar), S(WideCharToMultiByte), S(LCMapStringEx), S(LCMapStringW), S(GetStringTypeW),
    S(GetUserDefaultLCID), S(GetUserDefaultLocaleName), S(GetLocaleInfoEx), S(IsValidLocaleName), S(CompareStringOrdinal),
    S(InitializeCriticalSection), S(InitializeCriticalSectionAndSpinCount), S(InitializeCriticalSectionEx),
    S(EnterCriticalSection), S(TryEnterCriticalSection), S(LeaveCriticalSection), S(DeleteCriticalSection),
    S(InitializeSRWLock), S(AcquireSRWLockExclusive), S(ReleaseSRWLockExclusive), S(AcquireSRWLockShared),
    S(ReleaseSRWLockShared), S(InitOnceExecuteOnce),
    S(SetUnhandledExceptionFilter), S(UnhandledExceptionFilter), S(SetErrorMode),
#undef S
    { NULL, NULL, NULL }
};
