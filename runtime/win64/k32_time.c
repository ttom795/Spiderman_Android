/* Time: performance counter, tick counts, system/local time, FILETIME and
 * SYSTEMTIME conversions, time zone, winmm timers, date/time formatting.
 *
 * QueryPerformanceCounter runs at 10 MHz from CLOCK_MONOTONIC (the frequency
 * Windows 10 reports on most PCs); tick counts come from the same clock.
 * Local time uses the device's time zone (localtime_r). */
#define K32_INTERNAL
#include "k32.h"
#include <stdio.h>
#include <string.h>
#include <time.h>

typedef struct { uint16_t wYear, wMonth, wDayOfWeek, wDay, wHour, wMinute, wSecond, wMilliseconds; } SYSTEMTIME;
typedef struct { LONG Bias; WCHAR StandardName[32]; SYSTEMTIME StandardDate; LONG StandardBias;
                 WCHAR DaylightName[32]; SYSTEMTIME DaylightDate; LONG DaylightBias; } TIME_ZONE_INFORMATION;
typedef struct { uint32_t lo, hi; } FILETIME_;
#define TIME_ZONE_ID_UNKNOWN  0u
#define TIME_ZONE_ID_STANDARD 1u
#define TIME_ZONE_ID_DAYLIGHT 2u
#define EPOCH_DIFF_100NS 116444736000000000ull     /* 1601-01-01 to 1970-01-01 */

uint64_t rt64_mono_ns(void);   /* core/dispatch.c: the ARM timer register, no system call */
uint64_t k32_now_100ns(void) { return rt64_mono_ns() / 100; }
static uint64_t utc_100ns(void) {          /* FILETIME now */
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    return k32_filetime_from_unix(ts.tv_sec, ts.tv_nsec);
}
static uint64_t ft_get(const void *p) { FILETIME_ f; memcpy(&f, p, 8); return (uint64_t)f.hi << 32 | f.lo; }
static void ft_set(void *p, uint64_t v) { FILETIME_ f = { (uint32_t)v, (uint32_t)(v >> 32) }; memcpy(p, &f, 8); }

/* ---------------------------------------------------------------- counters */
/* 0.1.140: the game's reads go through the shared clock (core/dispatch.c rt64_game_ns: ~30 ns instead of 254 ns on the
 * SM6125). The variable a QueryPerformanceCounter call writes to tells its wait loops apart. The port's own waits
 * still use k32_now_100ns (the timer register). */
uint64_t rt64_game_ns(int kind, const void *site);
BOOL w64_QueryPerformanceCounter(int64_t *c) { if (!c) return FALSE; *c = (int64_t)(rt64_game_ns(1, c) / 100); return TRUE; }
BOOL w64_QueryPerformanceFrequency(int64_t *f) { if (!f) return FALSE; *f = 10000000; return TRUE; }
DWORD w64_GetTickCount(void) { return (DWORD)(rt64_game_ns(2, __builtin_return_address(0)) / 1000000); }
uint64_t w64_GetTickCount64(void) { return rt64_game_ns(2, __builtin_return_address(0)) / 1000000; }
DWORD w64_timeGetTime(void) { return (DWORD)(rt64_game_ns(2, __builtin_return_address(0)) / 1000000); }
DWORD w64_timeBeginPeriod(DWORD p) { (void)p; return 0; }          /* TIMERR_NOERROR */
DWORD w64_timeEndPeriod(DWORD p) { (void)p; return 0; }
DWORD w64_timeGetDevCaps(void *caps, DWORD cb) {
    if (!caps || cb < 8) return 97;                                 /* TIMERR_STRUCT */
    uint32_t v[2] = { 1, 1000000 }; memcpy(caps, v, 8); return 0;
}
/* QueryInterruptTime / QueryUnbiasedInterruptTime(Precise) style helpers some CRTs use */
BOOL w64_QueryUnbiasedInterruptTime(uint64_t *t) { if (!t) return FALSE; *t = rt64_game_ns(1, t) / 100; return TRUE; }

/* ------------------------------------------------------- calendar helpers */
static int is_leap(int y) { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }
static const int MDAYS[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
/* FILETIME (100 ns since 1601) -> SYSTEMTIME, pure arithmetic (no time zone) */
static int ft_to_st(uint64_t ft, SYSTEMTIME *st) {
    if (ft >> 63) return 0;
    uint64_t ms_total = ft / 10000;
    uint64_t days = ms_total / 86400000ull; uint32_t ms = (uint32_t)(ms_total % 86400000ull);
    st->wDayOfWeek = (uint16_t)((days + 1) % 7);                    /* 1601-01-01 was a Monday */
    int y = 1601;
    for (;;) { /* 400-year cycles first for speed */
        if (days >= 146097) { days -= 146097; y += 400; continue; }
        int dy = is_leap(y) ? 366 : 365;
        if (days < (uint64_t)dy) break;
        days -= dy; y++;
    }
    int m = 0;
    for (; m < 12; m++) { int md = MDAYS[m] + (m == 1 && is_leap(y)); if (days < (uint64_t)md) break; days -= md; }
    st->wYear = (uint16_t)y; st->wMonth = (uint16_t)(m + 1); st->wDay = (uint16_t)(days + 1);
    st->wHour = (uint16_t)(ms / 3600000); st->wMinute = (uint16_t)(ms / 60000 % 60);
    st->wSecond = (uint16_t)(ms / 1000 % 60); st->wMilliseconds = (uint16_t)(ms % 1000);
    return 1;
}
static int st_to_ft(const SYSTEMTIME *st, uint64_t *ft) {
    int y = st->wYear, m = st->wMonth, d = st->wDay;
    if (y < 1601 || y > 30827 || m < 1 || m > 12 || d < 1 || d > MDAYS[m - 1] + (m == 2 && is_leap(y)) ||
        st->wHour > 23 || st->wMinute > 59 || st->wSecond > 59 || st->wMilliseconds > 999) return 0;
    uint64_t days = 0;
    int yy = 1601;
    while (y - yy >= 400) { days += 146097; yy += 400; }
    for (; yy < y; yy++) days += is_leap(yy) ? 366 : 365;
    for (int i = 0; i < m - 1; i++) days += MDAYS[i] + (i == 1 && is_leap(y));
    days += d - 1;
    *ft = ((days * 86400ull + st->wHour * 3600ull + st->wMinute * 60ull + st->wSecond) * 1000ull + st->wMilliseconds) * 10000ull;
    return 1;
}
/* local - UTC offset in seconds at UTC time `t` (unix) */
static long local_offset(time_t t) { struct tm lt; localtime_r(&t, &lt); return lt.tm_gmtoff; }

/* ---------------------------------------------------------------- SYSTEMTIME */
void w64_GetSystemTimeAsFileTime(void *ft) { ft_set(ft, utc_100ns()); }
void w64_GetSystemTimePreciseAsFileTime(void *ft) { ft_set(ft, utc_100ns()); }
void w64_GetSystemTime(SYSTEMTIME *st) { ft_to_st(utc_100ns(), st); }
void w64_GetLocalTime(SYSTEMTIME *st) {
    uint64_t u = utc_100ns();
    long off = local_offset((time_t)((u - EPOCH_DIFF_100NS) / 10000000ull));
    ft_to_st(u + (int64_t)off * 10000000ll, st);
}
BOOL w64_FileTimeToSystemTime(const void *ft, SYSTEMTIME *st) {
    if (!ft || !st || !ft_to_st(ft_get(ft), st)) { K32_ERR(ERROR_INVALID_PARAMETER); return FALSE; }
    return TRUE;
}
BOOL w64_SystemTimeToFileTime(const SYSTEMTIME *st, void *ft) {
    uint64_t v; if (!st || !ft || !st_to_ft(st, &v)) { K32_ERR(ERROR_INVALID_PARAMETER); return FALSE; }
    ft_set(ft, v); return TRUE;
}
BOOL w64_FileTimeToLocalFileTime(const void *in, void *out) {
    uint64_t u = ft_get(in);
    long off = local_offset((time_t)(((int64_t)u - (int64_t)EPOCH_DIFF_100NS) / 10000000ll));
    ft_set(out, u + (int64_t)off * 10000000ll); return TRUE;
}
BOOL w64_LocalFileTimeToFileTime(const void *in, void *out) {
    uint64_t l = ft_get(in);
    long off = local_offset((time_t)(((int64_t)l - (int64_t)EPOCH_DIFF_100NS) / 10000000ll));
    ft_set(out, l - (int64_t)off * 10000000ll); return TRUE;
}
/* The tz argument is ignored: the device's own zone is the only one we know. */
BOOL w64_SystemTimeToTzSpecificLocalTime(const TIME_ZONE_INFORMATION *tz, const SYSTEMTIME *utc, SYSTEMTIME *local) {
    (void)tz; uint64_t u;
    if (!utc || !local || !st_to_ft(utc, &u)) { K32_ERR(ERROR_INVALID_PARAMETER); return FALSE; }
    long off = local_offset((time_t)((u - EPOCH_DIFF_100NS) / 10000000ull));
    return ft_to_st(u + (int64_t)off * 10000000ll, local);
}
BOOL w64_FileTimeToDosDateTime(const void *ft, uint16_t *date, uint16_t *tim) {
    SYSTEMTIME st; if (!ft || !ft_to_st(ft_get(ft), &st) || st.wYear < 1980 || st.wYear > 2107) { K32_ERR(ERROR_INVALID_PARAMETER); return FALSE; }
    if (date) *date = (uint16_t)((st.wYear - 1980) << 9 | st.wMonth << 5 | st.wDay);
    if (tim) *tim = (uint16_t)(st.wHour << 11 | st.wMinute << 5 | st.wSecond / 2);
    return TRUE;
}
LONG w64_CompareFileTime(const void *a, const void *b) { uint64_t x = ft_get(a), y = ft_get(b); return x < y ? -1 : x > y; }

DWORD w64_GetTimeZoneInformation(TIME_ZONE_INFORMATION *tz) {
    if (!tz) return 0xFFFFFFFFu;
    memset(tz, 0, sizeof *tz);
    time_t now = time(NULL); struct tm lt; localtime_r(&now, &lt);
    /* Bias = UTC - local, in minutes; daylight rules are not reproduced (none of
     * the game's uses need them), the current offset goes in Bias. */
    tz->Bias = (LONG)(-lt.tm_gmtoff / 60);
    const char *sn = tzname[0] ? tzname[0] : "UTC", *dn = tzname[1] ? tzname[1] : sn;
    k32_utf8_to_w(sn, tz->StandardName, 32); k32_utf8_to_w(dn, tz->DaylightName, 32);
    return lt.tm_isdst > 0 ? TIME_ZONE_ID_DAYLIGHT : TIME_ZONE_ID_UNKNOWN;
}
DWORD w64_GetDynamicTimeZoneInformation(void *dtz) {
    /* DYNAMIC_TIME_ZONE_INFORMATION starts with a TIME_ZONE_INFORMATION; the rest stays zero */
    if (!dtz) return 0xFFFFFFFFu;
    memset(dtz, 0, 432);
    return w64_GetTimeZoneInformation((TIME_ZONE_INFORMATION *)dtz);
}

/* ------------------------------------------------------- date / time text */
/* Pictures only (format strings); locale-specific default formats are en-US. */
static size_t fmt_date(const SYSTEMTIME *st, const char *pic, char *out, size_t n) {
    static const char *const MON[] = { "January","February","March","April","May","June","July","August","September","October","November","December" };
    static const char *const DAY[] = { "Sunday","Monday","Tuesday","Wednesday","Thursday","Friday","Saturday" };
    size_t k = 0;
    for (const char *p = pic; *p && k + 16 < n; ) {
        char c = *p; int r = 1; while (p[r] == c) r++;
        if (c == '\'') { p++; while (*p && *p != '\'' && k + 1 < n) out[k++] = *p++; if (*p) p++; continue; }
        if (c == 'd') {
            if (r == 1) k += snprintf(out + k, n - k, "%d", st->wDay); else if (r == 2) k += snprintf(out + k, n - k, "%02d", st->wDay);
            else if (r == 3) k += snprintf(out + k, n - k, "%.3s", DAY[st->wDayOfWeek % 7]); else k += snprintf(out + k, n - k, "%s", DAY[st->wDayOfWeek % 7]);
        } else if (c == 'M') {
            if (r == 1) k += snprintf(out + k, n - k, "%d", st->wMonth); else if (r == 2) k += snprintf(out + k, n - k, "%02d", st->wMonth);
            else if (r == 3) k += snprintf(out + k, n - k, "%.3s", MON[(st->wMonth + 11) % 12]); else k += snprintf(out + k, n - k, "%s", MON[(st->wMonth + 11) % 12]);
        } else if (c == 'y') {
            if (r <= 2) k += snprintf(out + k, n - k, r == 1 ? "%d" : "%02d", st->wYear % 100); else k += snprintf(out + k, n - k, "%d", st->wYear);
        } else if (c == 'g') { k += snprintf(out + k, n - k, "A.D."); }
        else if (c == 'h' || c == 'H') {
            int h = c == 'h' ? (st->wHour % 12 ? st->wHour % 12 : 12) : st->wHour;
            k += snprintf(out + k, n - k, r >= 2 ? "%02d" : "%d", h);
        } else if (c == 'm') k += snprintf(out + k, n - k, r >= 2 ? "%02d" : "%d", st->wMinute);
        else if (c == 's') k += snprintf(out + k, n - k, r >= 2 ? "%02d" : "%d", st->wSecond);
        else if (c == 't') k += snprintf(out + k, n - k, r >= 2 ? "%s" : "%.1s", st->wHour < 12 ? "AM" : "PM");
        else { for (int i = 0; i < r && k + 1 < n; i++) out[k++] = c; }
        p += r;
    }
    out[k] = 0; return k;
}
#define DATE_LONGDATE 2u
#define TIME_NOSECONDS 2u
#define TIME_NOMINUTESORSECONDS 1u
#define TIME_FORCE24HOURFORMAT 8u
static int date_common(DWORD flags, const SYSTEMTIME *st, const char *pic, char *buf, size_t n) {
    SYSTEMTIME now; if (!st) { w64_GetLocalTime(&now); st = &now; }
    if (!pic) pic = (flags & DATE_LONGDATE) ? "dddd, MMMM d, yyyy" : "M/d/yyyy";
    return (int)fmt_date(st, pic, buf, n);
}
static int time_common(DWORD flags, const SYSTEMTIME *st, const char *pic, char *buf, size_t n) {
    SYSTEMTIME now; if (!st) { w64_GetLocalTime(&now); st = &now; }
    if (!pic) {
        int h24 = flags & TIME_FORCE24HOURFORMAT;
        pic = (flags & TIME_NOMINUTESORSECONDS) ? (h24 ? "HH" : "h tt") : (flags & TIME_NOSECONDS) ? (h24 ? "HH:mm" : "h:mm tt") : (h24 ? "HH:mm:ss" : "h:mm:ss tt");
    }
    return (int)fmt_date(st, pic, buf, n);
}
static int out_a(const char *s, int len, char *dst, int cch) {
    if (cch == 0) return len + 1;
    if (len + 1 > cch) { K32_ERR(ERROR_INSUFFICIENT_BUFFER); return 0; }
    memcpy(dst, s, len + 1); return len + 1;
}
static int out_w(const char *s, WCHAR *dst, int cch) {
    WCHAR tmp[256]; int n = (int)k32_utf8_to_w(s, tmp, 256);
    if (cch == 0) return n;
    if (n > cch) { K32_ERR(ERROR_INSUFFICIENT_BUFFER); return 0; }
    memcpy(dst, tmp, n * 2); return n;
}
int w64_GetDateFormatA(DWORD lcid, DWORD flags, const SYSTEMTIME *st, LPCSTR pic, char *buf, int cch) {
    (void)lcid; char t[256]; int l = date_common(flags, st, pic, t, sizeof t); return out_a(t, l, buf, cch);
}
int w64_GetDateFormatW(DWORD lcid, DWORD flags, const SYSTEMTIME *st, LPCWSTR pic, WCHAR *buf, int cch) {
    (void)lcid; char p[128], t[256]; if (pic) k32_w_to_utf8(pic, p, sizeof p);
    date_common(flags, st, pic ? p : NULL, t, sizeof t); return out_w(t, buf, cch);
}
int w64_GetTimeFormatA(DWORD lcid, DWORD flags, const SYSTEMTIME *st, LPCSTR pic, char *buf, int cch) {
    (void)lcid; char t[256]; int l = time_common(flags, st, pic, t, sizeof t); return out_a(t, l, buf, cch);
}
int w64_GetTimeFormatW(DWORD lcid, DWORD flags, const SYSTEMTIME *st, LPCWSTR pic, WCHAR *buf, int cch) {
    (void)lcid; char p[128], t[256]; if (pic) k32_w_to_utf8(pic, p, sizeof p);
    time_common(flags, st, pic ? p : NULL, t, sizeof t); return out_w(t, buf, cch);
}
int w64_GetDateFormatEx(LPCWSTR loc, DWORD flags, const SYSTEMTIME *st, LPCWSTR pic, WCHAR *buf, int cch, LPCWSTR cal) {
    (void)loc; (void)cal; return w64_GetDateFormatW(0, flags, st, pic, buf, cch);
}
int w64_GetTimeFormatEx(LPCWSTR loc, DWORD flags, const SYSTEMTIME *st, LPCWSTR pic, WCHAR *buf, int cch) {
    (void)loc; return w64_GetTimeFormatW(0, flags, st, pic, buf, cch);
}

const W64Shim w64_k32_time_shims[] = {
#define K(n) W64_SHIM("KERNEL32.dll", n),
    K(QueryPerformanceCounter) K(QueryPerformanceFrequency) K(GetTickCount) K(GetTickCount64) K(QueryUnbiasedInterruptTime)
    K(GetSystemTimeAsFileTime) K(GetSystemTimePreciseAsFileTime) K(GetSystemTime) K(GetLocalTime)
    K(FileTimeToSystemTime) K(SystemTimeToFileTime) K(FileTimeToLocalFileTime) K(LocalFileTimeToFileTime)
    K(SystemTimeToTzSpecificLocalTime) K(FileTimeToDosDateTime) K(CompareFileTime)
    K(GetTimeZoneInformation) K(GetDynamicTimeZoneInformation)
    K(GetDateFormatA) K(GetDateFormatW) K(GetTimeFormatA) K(GetTimeFormatW) K(GetDateFormatEx) K(GetTimeFormatEx)
#undef K
    W64_SHIM("WINMM.dll", timeGetTime), W64_SHIM("WINMM.dll", timeBeginPeriod),
    W64_SHIM("WINMM.dll", timeEndPeriod), W64_SHIM("WINMM.dll", timeGetDevCaps),
    { NULL, NULL, NULL }
};
