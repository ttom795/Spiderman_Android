/* Strings and locale: code pages (ANSI = 1252, UTF-8), comparisons and case
 * mapping, locale info (en-US), FormatMessage, debug output, environment
 * variables, the command line ("...\Spider-Man.exe" -nolauncher), pointer
 * encoding, MulDiv.
 *
 * Text conversion handles UTF-16 surrogate pairs; ANSI is Windows-1252 (the
 * code page an en-US Windows reports). Locale-aware comparisons are ordinal
 * with simple case folding (Latin-1 and ASCII), which is what the game's
 * config/file-name comparisons need. */
#define K32_INTERNAL
#include "k32.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <stdarg.h>

#define CP_ACP 0u
#define CP_OEMCP 1u
#define CP_THREAD_ACP 3u
#define CP_UTF8 65001u
#define CP_1252 1252u
#define MB_ERR_INVALID_CHARS 0x8u
#define WC_ERR_INVALID_CHARS 0x80u

/* ------------------------------------------------------------ Windows-1252 */
static const uint16_t CP1252_HI[32] = {   /* 0x80..0x9F */
    0x20AC,0x0081,0x201A,0x0192,0x201E,0x2026,0x2020,0x2021,0x02C6,0x2030,0x0160,0x2039,0x0152,0x008D,0x017D,0x008F,
    0x0090,0x2018,0x2019,0x201C,0x201D,0x2022,0x2013,0x2014,0x02DC,0x2122,0x0161,0x203A,0x0153,0x009D,0x017E,0x0178 };
static uint16_t from1252(uint8_t c) { return c >= 0x80 && c < 0xA0 ? CP1252_HI[c - 0x80] : c; }
static int to1252(uint32_t u) {
    if (u < 0x80 || (u >= 0xA0 && u < 0x100)) return (int)u;
    for (int i = 0; i < 32; i++) if (CP1252_HI[i] == u) return 0x80 + i;
    return -1;
}
static UINT real_cp(UINT cp) { return (cp == CP_ACP || cp == CP_OEMCP || cp == CP_THREAD_ACP || cp == 437 || cp == 850) ? CP_1252 : cp; }

/* decode one UTF-8 sequence; returns bytes used, *u = code point or -1 (invalid) */
static int utf8_dec(const uint8_t *s, int n, int32_t *u) {
    uint8_t c = s[0];
    if (c < 0x80) { *u = c; return 1; }
    int len = c >= 0xF0 && c < 0xF5 ? 4 : c >= 0xE0 ? 3 : c >= 0xC2 && c < 0xE0 ? 2 : 0;
    if (!len || len > n) { *u = -1; return 1; }
    int32_t v = c & (0x7F >> len);
    for (int i = 1; i < len; i++) { if ((s[i] & 0xC0) != 0x80) { *u = -1; return i; } v = v << 6 | (s[i] & 0x3F); }
    if ((len == 3 && v < 0x800) || (len == 4 && (v < 0x10000 || v > 0x10FFFF)) || (v >= 0xD800 && v < 0xE000)) { *u = -1; return len; }
    *u = v; return len;
}

int w64_MultiByteToWideChar(UINT cp, DWORD flags, const char *src, int srclen, WCHAR *dst, int dstlen) {
    if (!src || dstlen < 0 || (dst == NULL && dstlen) || srclen == 0) { K32_ERR(ERROR_INVALID_PARAMETER); return 0; }
    if (srclen < 0) srclen = (int)strlen(src) + 1;
    cp = real_cp(cp);
    const uint8_t *s = (const uint8_t *)src; int k = 0;
    for (int i = 0; i < srclen; ) {
        int32_t u;
        if (cp == CP_UTF8) { i += utf8_dec(s + i, srclen - i, &u); if (u < 0) { if (flags & MB_ERR_INVALID_CHARS) { K32_ERR(ERROR_NO_UNICODE_TRANSLATION); return 0; } u = 0xFFFD; } }
        else { u = from1252(s[i++]); }
        int need = u >= 0x10000 ? 2 : 1;
        if (dstlen) {
            if (k + need > dstlen) { K32_ERR(ERROR_INSUFFICIENT_BUFFER); return 0; }
            if (need == 2) { u -= 0x10000; dst[k] = (WCHAR)(0xD800 | u >> 10); dst[k + 1] = (WCHAR)(0xDC00 | (u & 0x3FF)); }
            else dst[k] = (WCHAR)u;
        }
        k += need;
    }
    return k;
}
int w64_WideCharToMultiByte(UINT cp, DWORD flags, const WCHAR *src, int srclen, char *dst, int dstlen,
                            const char *defchar, BOOL *used_def) {
    if (!src || dstlen < 0 || (dst == NULL && dstlen) || srclen == 0) { K32_ERR(ERROR_INVALID_PARAMETER); return 0; }
    if (srclen < 0) { srclen = 0; while (src[srclen]) srclen++; srclen++; }
    cp = real_cp(cp);
    if (used_def) *used_def = FALSE;
    int k = 0;
    for (int i = 0; i < srclen; i++) {
        uint32_t u = src[i]; uint8_t b[4]; int nb;
        if (u >= 0xD800 && u < 0xDC00 && i + 1 < srclen && src[i + 1] >= 0xDC00 && src[i + 1] < 0xE000) {
            u = 0x10000 + ((u - 0xD800) << 10) + (src[i + 1] - 0xDC00); i++;
        } else if (u >= 0xD800 && u < 0xE000) {
            if (cp == CP_UTF8 && (flags & WC_ERR_INVALID_CHARS)) { K32_ERR(ERROR_NO_UNICODE_TRANSLATION); return 0; }
            u = 0xFFFD;
        }
        if (cp == CP_UTF8) {
            if (u < 0x80) { b[0] = (uint8_t)u; nb = 1; }
            else if (u < 0x800) { b[0] = (uint8_t)(0xC0 | u >> 6); b[1] = (uint8_t)(0x80 | (u & 63)); nb = 2; }
            else if (u < 0x10000) { b[0] = (uint8_t)(0xE0 | u >> 12); b[1] = (uint8_t)(0x80 | (u >> 6 & 63)); b[2] = (uint8_t)(0x80 | (u & 63)); nb = 3; }
            else { b[0] = (uint8_t)(0xF0 | u >> 18); b[1] = (uint8_t)(0x80 | (u >> 12 & 63)); b[2] = (uint8_t)(0x80 | (u >> 6 & 63)); b[3] = (uint8_t)(0x80 | (u & 63)); nb = 4; }
        } else {
            int c = to1252(u);
            if (c < 0) { c = defchar ? (uint8_t)defchar[0] : '?'; if (used_def) *used_def = TRUE; }
            b[0] = (uint8_t)c; nb = 1;
        }
        if (dstlen) { if (k + nb > dstlen) { K32_ERR(ERROR_INSUFFICIENT_BUFFER); return 0; } memcpy(dst + k, b, nb); }
        k += nb;
    }
    return k;
}
UINT w64_GetACP(void) { return CP_1252; }
UINT w64_GetOEMCP(void) { return 437; }
UINT w64_GetConsoleOutputCP(void) { return CP_UTF8; }
BOOL w64_IsValidCodePage(UINT cp) { return cp == CP_1252 || cp == CP_UTF8 || cp == 437 || cp == 850 || cp == 1200; }
typedef struct { UINT MaxCharSize; uint8_t DefaultChar[2]; uint8_t LeadByte[12]; } CPINFO;
BOOL w64_GetCPInfo(UINT cp, CPINFO *ci) {
    cp = real_cp(cp);
    if (!ci || !w64_IsValidCodePage(cp)) { K32_ERR(ERROR_INVALID_PARAMETER); return FALSE; }
    memset(ci, 0, sizeof *ci); ci->MaxCharSize = cp == CP_UTF8 ? 4 : 1; ci->DefaultChar[0] = '?';
    return TRUE;
}

/* ------------------------------------------------------------ case / compare */
static uint32_t fold(uint32_t c) {                       /* upper-case to lower for ASCII + Latin-1 + Latin Ext-A */
    if (c >= 'A' && c <= 'Z') return c + 32;
    if ((c >= 0xC0 && c <= 0xDE && c != 0xD7)) return c + 32;
    if (c >= 0x100 && c < 0x17F && !(c & 1) && c != 0x130) return c + 1;
    if (c >= 0x391 && c <= 0x3AB && c != 0x3A2) return c + 32;   /* Greek */
    if (c >= 0x410 && c <= 0x42F) return c + 32;                  /* Cyrillic */
    if (c >= 0x400 && c <= 0x40F) return c + 80;
    return c;
}
static uint32_t upper(uint32_t c) {
    if (c >= 'a' && c <= 'z') return c - 32;
    if (c >= 0xE0 && c <= 0xFE && c != 0xF7) return c - 32;
    if (c >= 0x101 && c < 0x180 && (c & 1) && c != 0x131) return c - 1;
    if (c >= 0x3B1 && c <= 0x3CB && c != 0x3C2) return c - 32;
    if (c >= 0x430 && c <= 0x44F) return c - 32;
    if (c >= 0x450 && c <= 0x45F) return c - 80;
    return c;
}
#define NORM_IGNORECASE 0x1u
#define LINGUISTIC_IGNORECASE 0x10u
#define NORM_IGNORENONSPACE 0x2u
#define SORT_STRINGSORT 0x1000u
#define CSTR_LESS_THAN 1
#define CSTR_EQUAL 2
#define CSTR_GREATER_THAN 3
static int wlen(const WCHAR *s) { int n = 0; while (s[n]) n++; return n; }
static int cmp_w(DWORD flags, const WCHAR *a, int na, const WCHAR *b, int nb) {
    if (!a || !b) { K32_ERR(ERROR_INVALID_PARAMETER); return 0; }
    if (na < 0) na = wlen(a);
    if (nb < 0) nb = wlen(b);
    int ic = flags & (NORM_IGNORECASE | LINGUISTIC_IGNORECASE);
    for (int i = 0; i < na && i < nb; i++) {
        uint32_t x = a[i], y = b[i];
        if (ic) { x = fold(x); y = fold(y); }
        if (x != y) return x < y ? CSTR_LESS_THAN : CSTR_GREATER_THAN;
    }
    return na == nb ? CSTR_EQUAL : na < nb ? CSTR_LESS_THAN : CSTR_GREATER_THAN;
}
int w64_CompareStringW(DWORD lcid, DWORD flags, LPCWSTR a, int na, LPCWSTR b, int nb) { (void)lcid; return cmp_w(flags, a, na, b, nb); }
int w64_CompareStringEx(LPCWSTR loc, DWORD flags, LPCWSTR a, int na, LPCWSTR b, int nb, void *ver, void *res, LPARAM sort) {
    (void)loc; (void)ver; (void)res; (void)sort; return cmp_w(flags, a, na, b, nb);
}
int w64_CompareStringOrdinal(LPCWSTR a, int na, LPCWSTR b, int nb, BOOL ic) { return cmp_w(ic ? NORM_IGNORECASE : 0, a, na, b, nb); }
int w64_CompareStringA(DWORD lcid, DWORD flags, LPCSTR a, int na, LPCSTR b, int nb) {
    (void)lcid; if (!a || !b) { K32_ERR(ERROR_INVALID_PARAMETER); return 0; }
    if (na < 0) na = (int)strlen(a);
    if (nb < 0) nb = (int)strlen(b);
    for (int i = 0; i < na && i < nb; i++) {
        uint32_t x = from1252((uint8_t)a[i]), y = from1252((uint8_t)b[i]);
        if (flags & NORM_IGNORECASE) { x = fold(x); y = fold(y); }
        if (x != y) return x < y ? CSTR_LESS_THAN : CSTR_GREATER_THAN;
    }
    return na == nb ? CSTR_EQUAL : na < nb ? CSTR_LESS_THAN : CSTR_GREATER_THAN;
}
int w64_lstrcmpA(LPCSTR a, LPCSTR b) { if (!a || !b) return a ? 1 : b ? -1 : 0; return w64_CompareStringA(0, 0, a, -1, b, -1) - 2; }
int w64_lstrcmpiA(LPCSTR a, LPCSTR b) { if (!a || !b) return a ? 1 : b ? -1 : 0; return w64_CompareStringA(0, NORM_IGNORECASE, a, -1, b, -1) - 2; }
int w64_lstrcmpW(LPCWSTR a, LPCWSTR b) { if (!a || !b) return a ? 1 : b ? -1 : 0; return cmp_w(0, a, -1, b, -1) - 2; }
int w64_lstrcmpiW(LPCWSTR a, LPCWSTR b) { if (!a || !b) return a ? 1 : b ? -1 : 0; return cmp_w(NORM_IGNORECASE, a, -1, b, -1) - 2; }
int w64_lstrlenA(LPCSTR s) { return s ? (int)strlen(s) : 0; }
int w64_lstrlenW(LPCWSTR s) { return s ? wlen(s) : 0; }
WCHAR *w64_lstrcpyW(WCHAR *d, LPCWSTR s) { if (!d || !s) return NULL; int i = 0; do d[i] = s[i]; while (s[i++]); return d; }
WCHAR *w64_lstrcpynW(WCHAR *d, LPCWSTR s, int n) {
    if (!d || !s || n <= 0) return d; int i = 0; for (; i < n - 1 && s[i]; i++) d[i] = s[i]; d[i] = 0; return d;
}
char *w64_lstrcpyA(char *d, LPCSTR s) { if (!d || !s) return NULL; return strcpy(d, s); }
char *w64_lstrcpynA(char *d, LPCSTR s, int n) { if (!d || !s || n <= 0) return d; int i = 0; for (; i < n - 1 && s[i]; i++) d[i] = s[i]; d[i] = 0; return d; }

#define LCMAP_LOWERCASE 0x100u
#define LCMAP_UPPERCASE 0x200u
#define LCMAP_SORTKEY   0x400u
#define LCMAP_BYTEREV   0x800u
static int lcmap_w(DWORD flags, LPCWSTR src, int n, WCHAR *dst, int dn) {
    if (!src || dn < 0) { K32_ERR(ERROR_INVALID_PARAMETER); return 0; }
    if (n < 0) n = wlen(src) + 1;
    if (flags & LCMAP_SORTKEY) {            /* byte string: folded UTF-16BE, terminated */
        int need = n * 2 + 1;
        if (!dn) return need;
        if (dn < need) { K32_ERR(ERROR_INSUFFICIENT_BUFFER); return 0; }
        uint8_t *o = (uint8_t *)dst; int k = 0;
        for (int i = 0; i < n && src[i]; i++) { uint32_t c = (flags & NORM_IGNORECASE) ? fold(src[i]) : src[i]; o[k++] = (uint8_t)(c >> 8); o[k++] = (uint8_t)c; }
        o[k++] = 0; return k;
    }
    if (!dn) return n;
    if (dn < n) { K32_ERR(ERROR_INSUFFICIENT_BUFFER); return 0; }
    for (int i = 0; i < n; i++) {
        uint32_t c = src[i];
        if (flags & LCMAP_LOWERCASE) c = fold(c); else if (flags & LCMAP_UPPERCASE) c = upper(c);
        if (flags & LCMAP_BYTEREV) c = (c >> 8 | c << 8) & 0xFFFF;
        dst[i] = (WCHAR)c;
    }
    return n;
}
int w64_LCMapStringW(DWORD lcid, DWORD flags, LPCWSTR s, int n, WCHAR *d, int dn) { (void)lcid; return lcmap_w(flags, s, n, d, dn); }
int w64_LCMapStringEx(LPCWSTR loc, DWORD flags, LPCWSTR s, int n, WCHAR *d, int dn, void *ver, void *res, LPARAM h) {
    (void)loc; (void)ver; (void)res; (void)h; return lcmap_w(flags, s, n, d, dn);
}
WCHAR *w64_CharUpperW(WCHAR *s) {
    if ((uintptr_t)s < 0x10000) return (WCHAR *)(uintptr_t)upper((uint32_t)(uintptr_t)s);
    for (WCHAR *p = s; *p; p++) *p = (WCHAR)upper(*p); return s;
}
WCHAR *w64_CharLowerW(WCHAR *s) {
    if ((uintptr_t)s < 0x10000) return (WCHAR *)(uintptr_t)fold((uint32_t)(uintptr_t)s);
    for (WCHAR *p = s; *p; p++) *p = (WCHAR)fold(*p); return s;
}

#define CT_CTYPE1 1u
#define CT_CTYPE2 2u
#define CT_CTYPE3 4u
#define C1_UPPER 0x1
#define C1_LOWER 0x2
#define C1_DIGIT 0x4
#define C1_SPACE 0x8
#define C1_PUNCT 0x10
#define C1_CNTRL 0x20
#define C1_BLANK 0x40
#define C1_XDIGIT 0x80
#define C1_ALPHA 0x100
#define C1_DEFINED 0x200
static uint16_t ctype1(uint32_t c) {
    uint16_t t = C1_DEFINED;
    if (c < 0x20 || c == 0x7F || (c >= 0x80 && c < 0xA0)) t |= C1_CNTRL;
    if (c == ' ' || c == '\t' || c == 0xA0 || c == 0x3000) t |= C1_SPACE | C1_BLANK;
    else if (c >= '\t' && c <= '\r') t |= C1_SPACE;
    if (c >= '0' && c <= '9') t |= C1_DIGIT | C1_XDIGIT;
    if ((c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')) t |= C1_XDIGIT;
    if (fold(c) != c) t |= C1_UPPER | C1_ALPHA;
    else if (upper(c) != c) t |= C1_LOWER | C1_ALPHA;
    else if ((c >= 0xAA && c != 0xD7 && c != 0xF7 && c > 0xBF) || c == 0xAA || c == 0xBA || (c >= 0x3040 && c < 0xA000) || (c >= 0xAC00 && c < 0xD7A4)) t |= C1_ALPHA;
    if (!(t & (C1_CNTRL | C1_SPACE | C1_ALPHA | C1_DIGIT)) && c > 0x20 && c < 0x3000) t |= C1_PUNCT;
    return t;
}
BOOL w64_GetStringTypeW(DWORD type, LPCWSTR s, int n, uint16_t *out) {
    if (!s || !out) { K32_ERR(ERROR_INVALID_PARAMETER); return FALSE; }
    if (n < 0) n = wlen(s) + 1;
    for (int i = 0; i < n; i++) out[i] = type == CT_CTYPE1 ? ctype1(s[i]) : 0;
    return TRUE;
}
BOOL w64_GetStringTypeExW(DWORD lcid, DWORD type, LPCWSTR s, int n, uint16_t *out) { (void)lcid; return w64_GetStringTypeW(type, s, n, out); }

/* ------------------------------------------------------------------ locale */
#define LOCALE_USER_DEFAULT 0x400u
#define LCID_EN_US 0x409u
#define LOCALE_NOUSEROVERRIDE 0x80000000u
#define LOCALE_RETURN_NUMBER  0x20000000u
#define LOCALE_ALLOW_NEUTRAL_NAMES 0x08000000u
typedef struct { DWORD type; const char *val; } LInfo;
static const LInfo EN_US[] = {
    { 0x01, "0409" }, { 0x02, "English (United States)" }, { 0x03, "ENU" }, { 0x04, "English" }, { 0x05, "1" },
    { 0x06, "United States" }, { 0x07, "USA" }, { 0x08, "United States" }, { 0x09, "1" }, { 0x0A, "1" },
    { 0x0B, "437" }, { 0x0C, "," }, { 0x0D, "1" }, { 0x0E, "." }, { 0x0F, "," }, { 0x10, "3;0" }, { 0x11, "2" },
    { 0x12, "1" }, { 0x14, "$" }, { 0x15, "USD" }, { 0x16, "." }, { 0x17, "," }, { 0x18, "3;0" }, { 0x19, "2" },
    { 0x1A, "2" }, { 0x1B, "0" }, { 0x1C, "0" }, { 0x1D, "/" }, { 0x1E, ":" }, { 0x1F, "M/d/yyyy" },
    { 0x20, "dddd, MMMM d, yyyy" }, { 0x21, "0" }, { 0x22, "0" }, { 0x23, "0" }, { 0x24, "0" }, { 0x25, "0" }, { 0x26, "0" },
    { 0x28, "AM" }, { 0x29, "PM" }, { 0x2A, "Monday" }, { 0x31, "Mon" }, { 0x38, "January" }, { 0x44, "Jan" },
    { 0x50, "" }, { 0x51, "-" }, { 0x56, "0" }, { 0x57, "0" }, { 0x59, "en" }, { 0x5A, "US" }, { 0x5B, "en-US" },
    { 0x5C, "en-US" }, { 0x5D, "Latn;" }, { 0x5E, "-" }, { 0x67, "en" }, { 0x6C, "English (United States)" },
    { 0x6E, "English" }, { 0x72, "United States" }, { 0x74, "en-US" }, { 0x7B, "en-US" }, { 0x1001, "English" },
    { 0x1002, "United States" }, { 0x1003, "h:mm:ss tt" }, { 0x1004, "1252" }, { 0x1005, "0" }, { 0x1006, "0" },
    { 0x1007, "US Dollar" }, { 0x1008, "US Dollar" }, { 0x1009, "1" }, { 0x100A, "0" }, { 0x100B, "0" }, { 0x100C, "0" },
    { 0x100D, "1" }, { 0x1010, "1" }, { 0x1011, "1" }, { 0x1012, "1" }, { 0x1014, "0" }, { 0x1015, "0" }, { 0x1016, "0" },
    { 0x1017, "0" }, { 0x1018, "0" }, { 0x1019, "1" }, { 0x101A, "1" }, { 0x101B, "0" }, { 0x101C, "0" }, { 0x101D, "0" },
    { 0x101E, "0" }, { 0x101F, "0" }, { 0x1020, "0" }, { 0x1022, "0" }, { 0x1023, "0" }, { 0x1024, "0" }, { 0x1025, "1" },
    { 0x1026, "MMMM d" }, { 0x1027, "M/d/yyyy" }, { 0x1028, "0" }, { 0x1029, "0" }, { 0x102A, "0" }, { 0x1030, "0" },
};
static const char *linfo(DWORD type) {
    type &= ~(LOCALE_NOUSEROVERRIDE | LOCALE_RETURN_NUMBER | LOCALE_ALLOW_NEUTRAL_NAMES | 0x40000000u);
    for (unsigned i = 0; i < sizeof EN_US / sizeof *EN_US; i++) if (EN_US[i].type == type) return EN_US[i].val;
    return NULL;
}
static int locale_ok_lcid(DWORD l) { return l == 0 || l == LOCALE_USER_DEFAULT || l == 0x800 || l == 0x7F || l == LCID_EN_US || l == 9; }
static int linfo_w(DWORD type, WCHAR *buf, int cch) {
    const char *v = linfo(type);
    if (!v) { K32_ERR(ERROR_INVALID_PARAMETER); return 0; }
    if (type & LOCALE_RETURN_NUMBER) {
        DWORD num = (DWORD)strtoul(v, NULL, (type & 0xFFFF) == 1 ? 16 : 10);
        if (!cch) return 2;
        if (cch < 2) { K32_ERR(ERROR_INSUFFICIENT_BUFFER); return 0; }
        memcpy(buf, &num, 4); return 2;
    }
    WCHAR tmp[128]; int n = (int)k32_utf8_to_w(v, tmp, 128);
    if (!cch) return n;
    if (cch < n) { K32_ERR(ERROR_INSUFFICIENT_BUFFER); return 0; }
    memcpy(buf, tmp, n * 2); return n;
}
int w64_GetLocaleInfoW(DWORD lcid, DWORD type, WCHAR *buf, int cch) {
    if (!locale_ok_lcid(lcid)) { K32_ERR(ERROR_INVALID_PARAMETER); return 0; }
    return linfo_w(type, buf, cch);
}
int w64_GetLocaleInfoEx(LPCWSTR name, DWORD type, WCHAR *buf, int cch) { (void)name; return linfo_w(type, buf, cch); }
int w64_GetLocaleInfoA(DWORD lcid, DWORD type, char *buf, int cch) {
    if (!locale_ok_lcid(lcid)) { K32_ERR(ERROR_INVALID_PARAMETER); return 0; }
    const char *v = linfo(type);
    if (!v) { K32_ERR(ERROR_INVALID_PARAMETER); return 0; }
    if (type & LOCALE_RETURN_NUMBER) {
        DWORD num = (DWORD)strtoul(v, NULL, (type & 0xFFFF) == 1 ? 16 : 10);
        if (!cch) return 4;
        if (cch < 4) { K32_ERR(ERROR_INSUFFICIENT_BUFFER); return 0; }
        memcpy(buf, &num, 4); return 4;
    }
    int n = (int)strlen(v) + 1;
    if (!cch) return n;
    if (cch < n) { K32_ERR(ERROR_INSUFFICIENT_BUFFER); return 0; }
    memcpy(buf, v, n); return n;
}
DWORD w64_GetUserDefaultLCID(void) { return LCID_EN_US; }
DWORD w64_GetSystemDefaultLCID(void) { return LCID_EN_US; }
DWORD w64_GetThreadLocale(void) { return LCID_EN_US; }
uint16_t w64_GetUserDefaultLangID(void) { return 0x409; }
uint16_t w64_GetSystemDefaultLangID(void) { return 0x409; }
uint16_t w64_GetUserDefaultUILanguage(void) { return 0x409; }
uint16_t w64_GetSystemDefaultUILanguage(void) { return 0x409; }
static int put_name(WCHAR *buf, int cch) {
    static const WCHAR N[] = { 'e','n','-','U','S',0 };
    if (cch < 6) { K32_ERR(ERROR_INSUFFICIENT_BUFFER); return 0; }
    memcpy(buf, N, sizeof N); return 6;
}
int w64_GetUserDefaultLocaleName(WCHAR *buf, int cch) { return put_name(buf, cch); }
int w64_GetSystemDefaultLocaleName(WCHAR *buf, int cch) { return put_name(buf, cch); }
int w64_LCIDToLocaleName(DWORD lcid, WCHAR *buf, int cch, DWORD flags) {
    (void)flags; if (!locale_ok_lcid(lcid)) { K32_ERR(ERROR_INVALID_PARAMETER); return 0; }
    if (!cch) return 6; return put_name(buf, cch);
}
DWORD w64_LocaleNameToLCID(LPCWSTR name, DWORD flags) {
    (void)flags; char n[32]; if (!name) return LCID_EN_US; k32_w_to_utf8(name, n, sizeof n);
    return (!n[0] || !strcasecmp(n, "en-US") || !strcasecmp(n, "en") || !strcmp(n, "!x-sys-default-locale")) ? LCID_EN_US : 0;
}
BOOL w64_IsValidLocale(DWORD lcid, DWORD flags) { (void)flags; return locale_ok_lcid(lcid); }
BOOL w64_IsValidLocaleName(LPCWSTR name) { return w64_LocaleNameToLCID(name, 0) != 0; }
BOOL w64_EnumSystemLocalesW(uint64_t proc, DWORD flags) {
    (void)flags; if (!proc) { K32_ERR(ERROR_INVALID_PARAMETER); return FALSE; }
    static WCHAR id[] = { '0','0','0','0','0','4','0','9',0 };
    k32_call(proc, 1, (uint64_t)(uintptr_t)id, 0, 0, 0);
    return TRUE;
}
BOOL w64_EnumSystemLocalesEx(uint64_t proc, DWORD flags, LPARAM lp, void *res) {
    (void)flags; (void)res; if (!proc) { K32_ERR(ERROR_INVALID_PARAMETER); return FALSE; }
    static WCHAR nm[] = { 'e','n','-','U','S',0 };
    k32_call(proc, 3, (uint64_t)(uintptr_t)nm, 1 /* LOCALE_WINDOWS */, (uint64_t)lp, 0);
    return TRUE;
}
int w64_GetGeoInfoA(DWORD geo, DWORD type, char *buf, int cch, uint16_t lang) { (void)geo; (void)type; (void)buf; (void)cch; (void)lang; K32_ERR(ERROR_INVALID_PARAMETER); return 0; }
DWORD w64_GetUserGeoID(DWORD cls) { (void)cls; return 244; }   /* United States */

/* ---------------------------------------------------------- FormatMessage */
#define FORMAT_MESSAGE_ALLOCATE_BUFFER 0x100u
#define FORMAT_MESSAGE_IGNORE_INSERTS  0x200u
#define FORMAT_MESSAGE_FROM_STRING     0x400u
#define FORMAT_MESSAGE_FROM_HMODULE    0x800u
#define FORMAT_MESSAGE_FROM_SYSTEM     0x1000u
#define FORMAT_MESSAGE_ARGUMENT_ARRAY  0x2000u
#define FORMAT_MESSAGE_MAX_WIDTH_MASK  0xFFu
static const char *sys_message(DWORD id) {
    switch (id) {
    case 0: return "The operation completed successfully.";
    case ERROR_FILE_NOT_FOUND: return "The system cannot find the file specified.";
    case ERROR_PATH_NOT_FOUND: return "The system cannot find the path specified.";
    case ERROR_ACCESS_DENIED: return "Access is denied.";
    case ERROR_INVALID_HANDLE: return "The handle is invalid.";
    case ERROR_NOT_ENOUGH_MEMORY: return "Not enough memory resources are available to process this command.";
    case ERROR_INVALID_PARAMETER: return "The parameter is incorrect.";
    case ERROR_ALREADY_EXISTS: return "Cannot create a file when that file already exists.";
    case ERROR_DISK_FULL: return "There is not enough space on the disk.";
    case ERROR_IO_PENDING: return "Overlapped I/O operation is in progress.";
    }
    return NULL;
}
/* expand %1..%99 (with optional !fmt!) from va_list-free argument array, %n, %%, %0 */
static size_t format_msg(const char *src, int ignore, const uint64_t *args, int nargs, char *out, size_t n, int wide_args) {
    size_t k = 0;
    for (const char *p = src; *p && k + 1 < n; p++) {
        if (*p != '%' || ignore) {
            if (*p == '%' && ignore && p[1]) { out[k++] = *p++; if (k + 1 < n) out[k++] = *p; continue; }
            out[k++] = *p; continue;
        }
        p++;
        if (*p == '0') break;
        if (*p == 'n') { out[k++] = '\r'; if (k + 1 < n) out[k++] = '\n'; continue; }
        if (*p == '%' || *p == '!' || *p == '.' || *p == ' ' || *p == 'r' || *p == 't') { out[k++] = *p == 'r' ? '\r' : *p == 't' ? '\t' : *p; continue; }
        if (*p >= '1' && *p <= '9') {
            int idx = *p - '0'; if (p[1] >= '0' && p[1] <= '9') { idx = idx * 10 + (p[1] - '0'); p++; }
            char spec[16] = "s";
            if (p[1] == '!') { const char *e = strchr(p + 2, '!'); if (e && e - p - 2 < 15) { memcpy(spec, p + 2, e - p - 2); spec[e - p - 2] = 0; p = e; } }
            uint64_t a = idx <= nargs && args ? args[idx - 1] : 0;
            char tmp[1024];
            if (strchr(spec, 's') || strchr(spec, 'S')) {
                if (!a) snprintf(tmp, sizeof tmp, "(null)");
                else if (wide_args ^ (strchr(spec, 'S') != NULL)) k32_w_to_utf8((const WCHAR *)(uintptr_t)a, tmp, sizeof tmp);
                else snprintf(tmp, sizeof tmp, "%s", (const char *)(uintptr_t)a);
            } else { char f[20]; snprintf(f, sizeof f, "%%%s", spec); for (char *q = f; *q; q++) if (*q == 'I' && q[1] == '6' && q[2] == '4') { memmove(q, q + 3, strlen(q + 3) + 1); }
                     if (strpbrk(f, "uxXdi")) { char f2[24]; snprintf(f2, sizeof f2, "%s", f); size_t L = strlen(f2); memmove(f2 + L, f2 + L - 1, 2); f2[L - 1] = 'l'; snprintf(tmp, sizeof tmp, f2, (long)a); }
                     else snprintf(tmp, sizeof tmp, f, a); }
            for (char *q = tmp; *q && k + 1 < n; q++) out[k++] = *q;
            continue;
        }
        out[k++] = '%'; if (k + 1 < n) out[k++] = *p;
    }
    out[k] = 0; return k;
}
/* Arguments: only FORMAT_MESSAGE_ARGUMENT_ARRAY (an array of 64-bit values) is
 * supported for inserts; a va_list pointer from guest code can't be walked
 * here, so inserts read as (null) unless the array form is used. */
static DWORD fmt_common(DWORD flags, uint64_t srcp, DWORD id, int wide, void *buf, DWORD size, const uint64_t *args) {
    char src[4096], out[8192];
    if (flags & FORMAT_MESSAGE_FROM_STRING) {
        if (!srcp) { K32_ERR(ERROR_INVALID_PARAMETER); return 0; }
        if (wide) k32_w_to_utf8((const WCHAR *)(uintptr_t)srcp, src, sizeof src); else snprintf(src, sizeof src, "%s", (const char *)(uintptr_t)srcp);
    } else if (flags & FORMAT_MESSAGE_FROM_SYSTEM) {
        const char *m = sys_message(id);
        if (m) snprintf(src, sizeof src, "%s\r\n", m); else snprintf(src, sizeof src, "Error %u.\r\n", id);
    } else { K32_ERR(1815 /* ERROR_RESOURCE_TYPE_NOT_FOUND */); return 0; }
    const uint64_t *argv = (flags & FORMAT_MESSAGE_ARGUMENT_ARRAY) ? args : NULL;
    size_t len = format_msg(src, (flags & FORMAT_MESSAGE_IGNORE_INSERTS) != 0, argv, argv ? 99 : 0, out, sizeof out, wide);
    if (wide) {
        WCHAR wb[8192]; int wn = (int)k32_utf8_to_w(out, wb, 8192); DWORD chars = (DWORD)(wn - 1);
        if (flags & FORMAT_MESSAGE_ALLOCATE_BUFFER) {
            WCHAR *p = k32_local_alloc((size_t)wn * 2 > size * 2 ? (size_t)wn * 2 : size * 2 + 2);
            if (!p) { K32_ERR(ERROR_NOT_ENOUGH_MEMORY); return 0; }
            memcpy(p, wb, wn * 2); *(WCHAR **)buf = p; return chars;
        }
        if (!buf || size < (DWORD)wn) { K32_ERR(ERROR_INSUFFICIENT_BUFFER); return 0; }
        memcpy(buf, wb, wn * 2); return chars;
    }
    if (flags & FORMAT_MESSAGE_ALLOCATE_BUFFER) {
        char *p = k32_local_alloc(len + 1 > size ? len + 1 : size + 1);
        if (!p) { K32_ERR(ERROR_NOT_ENOUGH_MEMORY); return 0; }
        memcpy(p, out, len + 1); *(char **)buf = p; return (DWORD)len;
    }
    if (!buf || size < len + 1) { K32_ERR(ERROR_INSUFFICIENT_BUFFER); return 0; }
    memcpy(buf, out, len + 1); return (DWORD)len;
}
DWORD w64_FormatMessageA(DWORD flags, uint64_t src, DWORD id, DWORD lang, char *buf, DWORD size, const uint64_t *args) {
    (void)lang; return fmt_common(flags, src, id, 0, buf, size, args);
}
DWORD w64_FormatMessageW(DWORD flags, uint64_t src, DWORD id, DWORD lang, WCHAR *buf, DWORD size, const uint64_t *args) {
    (void)lang; return fmt_common(flags, src, id, 1, buf, size, args);
}

/* ------------------------------------------------------------- debug output */
void w64_OutputDebugStringA(LPCSTR s) { if (s) { char t[2048]; snprintf(t, sizeof t, "%s", s); size_t l = strlen(t); while (l && (t[l - 1] == '\n' || t[l - 1] == '\r')) t[--l] = 0; w64_log("[debug] %s", t); } }
void w64_OutputDebugStringW(LPCWSTR s) { if (s) { char t[2048]; k32_w_to_utf8(s, t, sizeof t); w64_OutputDebugStringA(t); } }

/* ------------------------------------------------------------- environment */
/* The game's environment: a Windows-looking set, not the host's. */
typedef struct { char *name, *val; } EnvVar;
static EnvVar *g_env; static int g_nenv;
static pthread_mutex_t g_env_lock = PTHREAD_MUTEX_INITIALIZER;
static int env_find(const char *n) { for (int i = 0; i < g_nenv; i++) if (!strcasecmp(g_env[i].name, n)) return i; return -1; }
static void env_set(const char *n, const char *v) {
    int i = env_find(n);
    if (!v) { if (i >= 0) { free(g_env[i].name); free(g_env[i].val); g_env[i] = g_env[--g_nenv]; } return; }
    if (i < 0) { g_env = realloc(g_env, (g_nenv + 1) * sizeof *g_env); i = g_nenv++; g_env[i].name = strdup(n); g_env[i].val = NULL; }
    free(g_env[i].val); g_env[i].val = strdup(v);
}
void k32_env_init(void) {
    static const char *const DEF[][2] = {
        { "ALLUSERSPROFILE", "C:\\ProgramData" }, { "APPDATA", "C:\\Users\\Player\\AppData\\Roaming" },
        { "COMPUTERNAME", "ANDROID" }, { "ComSpec", "C:\\Windows\\system32\\cmd.exe" },
        { "HOMEDRIVE", "C:" }, { "HOMEPATH", "\\Users\\Player" }, { "LOCALAPPDATA", "C:\\Users\\Player\\AppData\\Local" },
        { "OS", "Windows_NT" }, { "PATH", "C:\\Windows\\system32;C:\\Windows" }, { "PATHEXT", ".COM;.EXE;.BAT;.CMD" },
        { "PROCESSOR_ARCHITECTURE", "AMD64" }, { "ProgramData", "C:\\ProgramData" }, { "ProgramFiles", "C:\\Program Files" },
        { "ProgramFiles(x86)", "C:\\Program Files (x86)" }, { "PUBLIC", "C:\\Users\\Public" }, { "SystemDrive", "C:" },
        { "SystemRoot", "C:\\Windows" }, { "TEMP", "C:\\Users\\Player\\AppData\\Local\\Temp" },
        { "TMP", "C:\\Users\\Player\\AppData\\Local\\Temp" }, { "USERDOMAIN", "ANDROID" }, { "USERNAME", "Player" },
        { "USERPROFILE", "C:\\Users\\Player" }, { "windir", "C:\\Windows" },
        { "SteamAppId", "1817070" }, { "SteamGameId", "1817070" },
    };
    pthread_mutex_lock(&g_env_lock);
    for (unsigned i = 0; i < sizeof DEF / sizeof *DEF; i++) if (env_find(DEF[i][0]) < 0) env_set(DEF[i][0], DEF[i][1]);
    char n[16]; snprintf(n, sizeof n, "%u", k32_ncpu()); env_set("NUMBER_OF_PROCESSORS", n);
    pthread_mutex_unlock(&g_env_lock);
}
static int copy_out_w(const char *v, WCHAR *buf, DWORD size) {   /* GetEnvironmentVariable return rules */
    WCHAR tmp[32768]; int n = (int)k32_utf8_to_w(v, tmp, 32768);
    if (!buf || size < (DWORD)n) return n;                          /* needed size incl NUL */
    memcpy(buf, tmp, n * 2); return n - 1;
}
DWORD w64_GetEnvironmentVariableW(LPCWSTR name, WCHAR *buf, DWORD size) {
    char n[256]; if (!name) { K32_ERR(ERROR_INVALID_PARAMETER); return 0; } k32_w_to_utf8(name, n, sizeof n);
    pthread_mutex_lock(&g_env_lock); int i = env_find(n); char *v = i >= 0 ? strdup(g_env[i].val) : NULL; pthread_mutex_unlock(&g_env_lock);
    if (!v) { K32_ERR(ERROR_ENVVAR_NOT_FOUND); return 0; }
    int r = copy_out_w(v, buf, size); free(v); return (DWORD)r;
}
DWORD w64_GetEnvironmentVariableA(LPCSTR name, char *buf, DWORD size) {
    if (!name) { K32_ERR(ERROR_INVALID_PARAMETER); return 0; }
    pthread_mutex_lock(&g_env_lock); int i = env_find(name); char *v = i >= 0 ? strdup(g_env[i].val) : NULL; pthread_mutex_unlock(&g_env_lock);
    if (!v) { K32_ERR(ERROR_ENVVAR_NOT_FOUND); return 0; }
    DWORD n = (DWORD)strlen(v);
    if (!buf || size < n + 1) { free(v); return n + 1; }
    memcpy(buf, v, n + 1); free(v); return n;
}
BOOL w64_SetEnvironmentVariableW(LPCWSTR name, LPCWSTR val) {
    char n[256], v[32768]; if (!name) { K32_ERR(ERROR_INVALID_PARAMETER); return FALSE; }
    k32_w_to_utf8(name, n, sizeof n); if (val) k32_w_to_utf8(val, v, sizeof v);
    pthread_mutex_lock(&g_env_lock); env_set(n, val ? v : NULL); pthread_mutex_unlock(&g_env_lock); return TRUE;
}
BOOL w64_SetEnvironmentVariableA(LPCSTR name, LPCSTR val) {
    if (!name) { K32_ERR(ERROR_INVALID_PARAMETER); return FALSE; }
    pthread_mutex_lock(&g_env_lock); env_set(name, val); pthread_mutex_unlock(&g_env_lock); return TRUE;
}
static size_t expand(const char *src, char *out, size_t n) {
    size_t k = 0;
    for (const char *p = src; *p && k + 1 < n; ) {
        if (*p == '%') {
            const char *e = strchr(p + 1, '%');
            if (e && e > p + 1 && e - p - 1 < 255) {
                char nm[256]; memcpy(nm, p + 1, e - p - 1); nm[e - p - 1] = 0;
                int i = env_find(nm);
                if (i >= 0) { for (const char *q = g_env[i].val; *q && k + 1 < n; q++) out[k++] = *q; p = e + 1; continue; }
            }
        }
        out[k++] = *p++;
    }
    out[k] = 0; return k;
}
DWORD w64_ExpandEnvironmentStringsW(LPCWSTR src, WCHAR *dst, DWORD size) {
    char s[32768], o[32768]; if (!src) { K32_ERR(ERROR_INVALID_PARAMETER); return 0; }
    k32_w_to_utf8(src, s, sizeof s);
    pthread_mutex_lock(&g_env_lock); expand(s, o, sizeof o); pthread_mutex_unlock(&g_env_lock);
    WCHAR tmp[32768]; int wn = (int)k32_utf8_to_w(o, tmp, 32768);
    if (dst && size >= (DWORD)wn) memcpy(dst, tmp, wn * 2);
    return (DWORD)wn;                                                /* chars incl NUL, as Windows */
}
DWORD w64_ExpandEnvironmentStringsA(LPCSTR src, char *dst, DWORD size) {
    char o[32768]; if (!src) { K32_ERR(ERROR_INVALID_PARAMETER); return 0; }
    pthread_mutex_lock(&g_env_lock); size_t n = expand(src, o, sizeof o); pthread_mutex_unlock(&g_env_lock);
    if (dst && size >= n + 1) memcpy(dst, o, n + 1);
    return (DWORD)(n + 1);
}
WCHAR *w64_GetEnvironmentStringsW(void) {
    pthread_mutex_lock(&g_env_lock);
    size_t total = 1;
    for (int i = 0; i < g_nenv; i++) total += strlen(g_env[i].name) + strlen(g_env[i].val) + 2;
    WCHAR *b = k32_local_alloc(total * 2 * 2), *p = b;   /* UTF-16 never needs more units than UTF-8 bytes */
    if (b) for (int i = 0; i < g_nenv; i++) {
        char kv[33000]; snprintf(kv, sizeof kv, "%s=%s", g_env[i].name, g_env[i].val);
        p += k32_utf8_to_w(kv, p, total * 2 - (size_t)(p - b));
    }
    if (b) *p = 0;
    pthread_mutex_unlock(&g_env_lock);
    return b;
}
char *w64_GetEnvironmentStringsA(void) {   /* also "GetEnvironmentStrings" */
    pthread_mutex_lock(&g_env_lock);
    size_t total = 1;
    for (int i = 0; i < g_nenv; i++) total += strlen(g_env[i].name) + strlen(g_env[i].val) + 2;
    char *b = k32_local_alloc(total), *p = b;
    if (b) { for (int i = 0; i < g_nenv; i++) p += sprintf(p, "%s=%s", g_env[i].name, g_env[i].val) + 1; *p = 0; }
    pthread_mutex_unlock(&g_env_lock);
    return b;
}
BOOL w64_FreeEnvironmentStringsW(WCHAR *p) { if (p && k32_local_free) k32_local_free(p); return TRUE; }
BOOL w64_FreeEnvironmentStringsA(char *p) { if (p && k32_local_free) k32_local_free(p); return TRUE; }

/* ------------------------------------------------------------- command line */
static char g_cmd_a[1200];
static WCHAR g_cmd_w[1200];
void k32_cmdline_init(const char *extra) {
    snprintf(g_cmd_a, sizeof g_cmd_a, "\"%s\\Spider-Man.exe\" -nolauncher%s%s", k32_win_game_dir, extra && *extra ? " " : "", extra ? extra : "");
    k32_utf8_to_w(g_cmd_a, g_cmd_w, sizeof g_cmd_w / sizeof *g_cmd_w);
}
LPCSTR w64_GetCommandLineA(void) { if (!g_cmd_a[0]) k32_cmdline_init(NULL); return g_cmd_a; }
LPCWSTR w64_GetCommandLineW(void) { if (!g_cmd_a[0]) k32_cmdline_init(NULL); return g_cmd_w; }

/* ------------------------------------------------------------- misc */
/* EncodePointer: identity. The game only round-trips values through the pair;
 * a constant XOR would add nothing on a system with no attacker model. */
uint64_t w64_EncodePointer(uint64_t p) { return p; }
uint64_t w64_DecodePointer(uint64_t p) { return p; }
uint64_t w64_EncodeSystemPointer(uint64_t p) { return p; }
uint64_t w64_DecodeSystemPointer(uint64_t p) { return p; }
int w64_MulDiv(int a, int b, int c) {       /* (a*b)/c rounded half away from zero; -1 on overflow or c == 0 */
    if (c == 0) return -1;
    int64_t r = (int64_t)a * b, q = r / c, rem = r % c;
    if (2 * (rem < 0 ? -rem : rem) >= (c < 0 ? -(int64_t)c : c)) q += ((r < 0) != (c < 0)) ? -1 : 1;
    if (q > 0x7FFFFFFF || q < -0x7FFFFFFFll - 1) return -1;
    return (int)q;
}

const W64Shim w64_k32_str_shims[] = {
#define K(n) W64_SHIM("KERNEL32.dll", n),
    K(MultiByteToWideChar) K(WideCharToMultiByte) K(GetACP) K(GetOEMCP) K(GetConsoleOutputCP) K(IsValidCodePage) K(GetCPInfo)
    K(CompareStringW) K(CompareStringEx) K(CompareStringOrdinal) K(CompareStringA)
    K(lstrcmpA) K(lstrcmpiA) K(lstrcmpW) K(lstrcmpiW) K(lstrlenA) K(lstrlenW) K(lstrcpyW) K(lstrcpynW) K(lstrcpyA) K(lstrcpynA)
    K(LCMapStringW) K(LCMapStringEx) K(GetStringTypeW) K(GetStringTypeExW)
    K(GetLocaleInfoW) K(GetLocaleInfoEx) K(GetLocaleInfoA) K(GetUserDefaultLCID) K(GetSystemDefaultLCID) K(GetThreadLocale)
    K(GetUserDefaultLangID) K(GetSystemDefaultLangID) K(GetUserDefaultUILanguage) K(GetSystemDefaultUILanguage)
    K(GetUserDefaultLocaleName) K(GetSystemDefaultLocaleName) K(LCIDToLocaleName) K(LocaleNameToLCID)
    K(IsValidLocale) K(IsValidLocaleName) K(EnumSystemLocalesW) K(EnumSystemLocalesEx) K(GetGeoInfoA) K(GetUserGeoID)
    K(FormatMessageA) K(FormatMessageW) K(OutputDebugStringA) K(OutputDebugStringW)
    K(GetEnvironmentVariableW) K(GetEnvironmentVariableA) K(SetEnvironmentVariableW) K(SetEnvironmentVariableA)
    K(ExpandEnvironmentStringsW) K(ExpandEnvironmentStringsA) K(GetEnvironmentStringsW) K(FreeEnvironmentStringsW)
    K(FreeEnvironmentStringsA)
    K(GetCommandLineA) K(GetCommandLineW)
    K(EncodePointer) K(DecodePointer) K(EncodeSystemPointer) K(DecodeSystemPointer) K(MulDiv)
#undef K
    { "KERNEL32.dll", "GetEnvironmentStrings", (W64Fn)w64_GetEnvironmentStringsA },
    { "KERNEL32.dll", "GetEnvironmentStringsA", (W64Fn)w64_GetEnvironmentStringsA },
    W64_SHIM("USER32.dll", CharUpperW), W64_SHIM("USER32.dll", CharLowerW),
    { NULL, NULL, NULL }
};
