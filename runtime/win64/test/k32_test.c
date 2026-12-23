/* Host tests for the 64-bit kernel32 layer (runtime/win64/k32_*.c).
 * Build: see k32_test.sh. Runs against a temporary game folder laid out like
 * the user's install (asset_archive/toc etc., different letter case). */
#include "../k32.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <stdatomic.h>

/* prototypes of the shims under test (as the game calls them) */
typedef struct { ULONG_PTR Internal, InternalHigh; DWORD Offset, OffsetHigh; HANDLE hEvent; } OVERLAPPED;
typedef struct { DWORD attr; DWORD ct[2], at[2], wt[2]; DWORD szhi, szlo, r0, r1; WCHAR name[260]; WCHAR alt[14]; } WFDW;
typedef struct { void *debug; _Atomic uint32_t lock; LONG recursion; _Atomic uint64_t owner; void *sem; uint64_t spin; } CS;
typedef struct { _Atomic uint32_t s; uint32_t pad; } SRW;
typedef struct { _Atomic uint32_t seq; uint32_t pad; } CV;
typedef struct { uint16_t y, mo, dow, d, h, mi, s, ms; } ST;
HANDLE w64_CreateFileW(LPCWSTR, DWORD, DWORD, void *, DWORD, DWORD, HANDLE);
HANDLE w64_CreateFileA(LPCSTR, DWORD, DWORD, void *, DWORD, DWORD, HANDLE);
BOOL w64_ReadFile(HANDLE, void *, DWORD, DWORD *, OVERLAPPED *);
BOOL w64_WriteFile(HANDLE, const void *, DWORD, DWORD *, OVERLAPPED *);
BOOL w64_GetOverlappedResult(HANDLE, OVERLAPPED *, DWORD *, BOOL);
BOOL w64_GetFileSizeEx(HANDLE, int64_t *);
BOOL w64_SetFilePointerEx(HANDLE, int64_t, int64_t *, DWORD);
DWORD w64_GetFileAttributesW(LPCWSTR);
BOOL w64_DeleteFileW(LPCWSTR);
BOOL w64_CreateDirectoryW(LPCWSTR, void *);
HANDLE w64_FindFirstFileW(LPCWSTR, WFDW *);
BOOL w64_FindNextFileW(HANDLE, WFDW *);
BOOL w64_FindClose(HANDLE);
HRESULT w64_SHGetFolderPathW(HWND, int, HANDLE, DWORD, LPWSTR);
DWORD w64_GetCurrentDirectoryW(DWORD, WCHAR *);
HANDLE w64_CreateThread(void *, size_t, uint64_t, void *, DWORD, DWORD *);
DWORD w64_WaitForSingleObject(HANDLE, DWORD);
DWORD w64_WaitForMultipleObjects(DWORD, const HANDLE *, BOOL, DWORD);
BOOL w64_GetExitCodeThread(HANDLE, DWORD *);
HANDLE w64_CreateEventW(void *, BOOL, BOOL, LPCWSTR);
BOOL w64_SetEvent(HANDLE); BOOL w64_ResetEvent(HANDLE);
HANDLE w64_CreateMutexW(void *, BOOL, LPCWSTR); BOOL w64_ReleaseMutex(HANDLE);
HANDLE w64_CreateSemaphoreW(void *, LONG, LONG, LPCWSTR); BOOL w64_ReleaseSemaphore(HANDLE, LONG, LONG *);
void w64_InitializeCriticalSection(CS *); void w64_EnterCriticalSection(CS *); void w64_LeaveCriticalSection(CS *); BOOL w64_TryEnterCriticalSection(CS *);
void w64_InitializeSRWLock(SRW *); void w64_AcquireSRWLockExclusive(SRW *); void w64_ReleaseSRWLockExclusive(SRW *);
void w64_AcquireSRWLockShared(SRW *); void w64_ReleaseSRWLockShared(SRW *);
void w64_InitializeConditionVariable(CV *); void w64_WakeAllConditionVariable(CV *); BOOL w64_SleepConditionVariableCS(CV *, CS *, DWORD);
BOOL w64_InitOnceExecuteOnce(_Atomic uint64_t *, uint64_t, void *, void **);
void *w64_CreateThreadpoolWork(uint64_t, void *, void *); void w64_SubmitThreadpoolWork(void *); void w64_CloseThreadpoolWork(void *);
void w64_Sleep(DWORD);
BOOL w64_QueryPerformanceCounter(int64_t *); BOOL w64_QueryPerformanceFrequency(int64_t *);
uint64_t w64_GetTickCount64(void);
void w64_GetSystemTime(ST *); BOOL w64_SystemTimeToFileTime(const ST *, void *); BOOL w64_FileTimeToSystemTime(const void *, ST *);
void w64_GetSystemTimeAsFileTime(void *);
BOOL w64_FileTimeToDosDateTime(const void *, uint16_t *, uint16_t *);
int w64_GetDateFormatW(DWORD, DWORD, const ST *, LPCWSTR, WCHAR *, int);
int w64_MultiByteToWideChar(UINT, DWORD, const char *, int, WCHAR *, int);
int w64_WideCharToMultiByte(UINT, DWORD, const WCHAR *, int, char *, int, const char *, BOOL *);
int w64_CompareStringW(DWORD, DWORD, LPCWSTR, int, LPCWSTR, int);
int w64_LCMapStringW(DWORD, DWORD, LPCWSTR, int, WCHAR *, int);
int w64_GetLocaleInfoW(DWORD, DWORD, WCHAR *, int);
int w64_GetUserDefaultLocaleName(WCHAR *, int);
DWORD w64_FormatMessageW(DWORD, uint64_t, DWORD, DWORD, WCHAR *, DWORD, const uint64_t *);
DWORD w64_GetEnvironmentVariableW(LPCWSTR, WCHAR *, DWORD);
DWORD w64_ExpandEnvironmentStringsW(LPCWSTR, WCHAR *, DWORD);
LPCWSTR w64_GetCommandLineW(void);
int w64_MulDiv(int, int, int);
BOOL w64_GetVersionExW(void *);
DWORD w64_GetFileVersionInfoSizeW(LPCWSTR, DWORD *); BOOL w64_GetFileVersionInfoW(LPCWSTR, DWORD, DWORD, void *);
BOOL w64_VerQueryValueW(void *, LPCWSTR, void **, UINT *);
BOOL w64_VerifyVersionInfoW(void *, DWORD, uint64_t); uint64_t w64_VerSetConditionMask(uint64_t, DWORD, uint8_t);
BOOL w64_GetLogicalProcessorInformationEx(DWORD, uint8_t *, DWORD *);
BOOL w64_GlobalMemoryStatusEx(void *);
BOOL w64_GetComputerNameW(WCHAR *, DWORD *); BOOL w64_GetUserNameW(WCHAR *, DWORD *);
DWORD w64_GetLastError(void);

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)
static WCHAR *W(const char *s) { static WCHAR b[8][1024]; static int i; WCHAR *o = b[i++ & 7]; k32_utf8_to_w(s, o, 1024); return o; }
static const char *U(const WCHAR *w) { static char b[4][2048]; static int i; char *o = b[i++ & 3]; k32_w_to_utf8(w, o, 2048); return o; }
static void put(const char *path, const char *data, size_t n) { FILE *f = fopen(path, "wb"); fwrite(data, 1, n, f); fclose(f); }

#define GENERIC_READ 0x80000000u
#define GENERIC_WRITE 0x40000000u
#define OPEN_EXISTING 3u
#define CREATE_ALWAYS 2u
#define FILE_FLAG_OVERLAPPED 0x40000000u
#define INVALID_HANDLE ((HANDLE)(intptr_t)-1)
#define GAME "C:\\Program Files (x86)\\Steam\\steamapps\\common\\Marvel's Spider-Man Remastered"

/* ---- thread helpers (host functions: k32_guest_call is not set) ---- */
static CS g_cs; static long g_counter; static SRW g_srw; static long g_shared;
static uint64_t th_add(uint64_t p) { for (int i = 0; i < 20000; i++) { w64_EnterCriticalSection(&g_cs); g_counter++; w64_LeaveCriticalSection(&g_cs); } return p + 1; }
static uint64_t th_srw(uint64_t p) { (void)p; for (int i = 0; i < 20000; i++) { w64_AcquireSRWLockExclusive(&g_srw); g_shared++; w64_ReleaseSRWLockExclusive(&g_srw); } return 0; }
static HANDLE g_ev;
static uint64_t th_wait_event(uint64_t p) { (void)p; return w64_WaitForSingleObject(g_ev, 5000); }
static CV g_cv; static int g_ready;
static uint64_t th_cv(uint64_t p) { (void)p; w64_EnterCriticalSection(&g_cs); while (!g_ready) w64_SleepConditionVariableCS(&g_cv, &g_cs, INFINITE); w64_LeaveCriticalSection(&g_cs); return 7; }
static _Atomic int g_once_runs;
static uint64_t once_fn(uint64_t once, uint64_t param, uint64_t ctx, uint64_t x) { (void)once; (void)param; (void)ctx; (void)x; g_once_runs++; return 1; }
static _Atomic int g_tp_runs;
static uint64_t tp_cb(uint64_t inst, uint64_t ctx, uint64_t work, uint64_t x) { (void)inst; (void)work; (void)x; g_tp_runs += (int)ctx; return 0; }
#define H(x) ((uint64_t)(uintptr_t)(x))

int main(void) {
    char tmp[] = "/tmp/k32testXXXXXX"; if (!mkdtemp(tmp)) return 2;
    char game[512], save[512], p[700];
    snprintf(game, sizeof game, "%s/game", tmp); snprintf(save, sizeof save, "%s/save", tmp);
    mkdir(game, 0755); mkdir(save, 0755);
    snprintf(p, sizeof p, "%s/asset_archive", game); mkdir(p, 0755);
    snprintf(p, sizeof p, "%s/asset_archive/toc", game); put(p, "TOCDATA0123456789", 17);
    /* a file bigger than one read(): 3 MB of a pattern */
    size_t big = 3u << 20; char *bb = malloc(big); for (size_t i = 0; i < big; i++) bb[i] = (char)(i * 7 + (i >> 12));
    snprintf(p, sizeof p, "%s/asset_archive/g00s000", game); put(p, bb, big);
    snprintf(p, sizeof p, "%s/Spider-Man.exe", game); put(p, "MZ", 2);
    k32_init(game, save, NULL);

    /* ---- paths and files ---- */
    char host[1024];
    CHECK(k32_host_path(GAME "\\ASSET_ARCHIVE\\TOC", host, sizeof host) == 1);
    CHECK(strstr(host, "/asset_archive/toc") != NULL);
    HANDLE h = w64_CreateFileW(W("asset_archive\\Toc"), GENERIC_READ, 1, NULL, OPEN_EXISTING, 0, NULL);   /* relative to the game folder */
    CHECK(h != INVALID_HANDLE);
    char buf[64] = {0}; DWORD got = 0;
    CHECK(w64_ReadFile(h, buf, 64, &got, NULL) && got == 17 && !memcmp(buf, "TOCDATA", 7));
    CHECK(w64_ReadFile(h, buf, 64, &got, NULL) && got == 0);       /* EOF: TRUE, 0 bytes */
    int64_t sz = 0; CHECK(w64_GetFileSizeEx(h, &sz) && sz == 17);
    int64_t np = 0; CHECK(w64_SetFilePointerEx(h, 3, &np, 0) && np == 3);
    CHECK(w64_ReadFile(h, buf, 3, &got, NULL) && got == 3 && !memcmp(buf, "DAT", 3));
    w64_CloseHandle(h);
    CHECK(w64_CreateFileW(W(GAME "\\nope.bin"), GENERIC_READ, 1, NULL, OPEN_EXISTING, 0, NULL) == INVALID_HANDLE && w64_GetLastError() == ERROR_FILE_NOT_FOUND);
    /* big synchronous read in one call */
    h = w64_CreateFileW(W(GAME "\\asset_archive\\G00S000"), GENERIC_READ, 1, NULL, OPEN_EXISTING, 0, NULL);
    char *rb = malloc(big); CHECK(h != INVALID_HANDLE && w64_ReadFile(h, rb, (DWORD)big, &got, NULL) && got == big && !memcmp(rb, bb, big));
    w64_CloseHandle(h);
    /* overlapped read at an offset, with an event */
    h = w64_CreateFileW(W(GAME "\\asset_archive\\g00s000"), GENERIC_READ, 1, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
    OVERLAPPED ov = {0}; ov.Offset = 1u << 20; ov.hEvent = w64_CreateEventW(NULL, TRUE, FALSE, NULL);
    memset(rb, 0, big);
    BOOL r = w64_ReadFile(h, rb, 1u << 20, NULL, &ov);
    CHECK(r || w64_GetLastError() == ERROR_IO_PENDING);
    CHECK(w64_WaitForSingleObject(ov.hEvent, 5000) == WAIT_OBJECT_0);
    CHECK(w64_GetOverlappedResult(h, &ov, &got, TRUE) && got == 1u << 20 && !memcmp(rb, bb + (1u << 20), 1u << 20));
    w64_CloseHandle(ov.hEvent); w64_CloseHandle(h);
    /* user folders map into the save folder */
    WCHAR docs[260]; CHECK(w64_SHGetFolderPathW(NULL, 5 /* CSIDL_PERSONAL */, NULL, 0, docs) == 0);
    CHECK(!strcmp(U(docs), "C:\\Users\\Player\\Documents"));
    char sub[300]; snprintf(sub, sizeof sub, "%s\\Marvel's Spider-Man Remastered", U(docs));
    CHECK(w64_CreateDirectoryW(W(sub), NULL));
    char fn[400]; snprintf(fn, sizeof fn, "%s\\settings.dat", sub);
    h = w64_CreateFileW(W(fn), GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    CHECK(h != INVALID_HANDLE && w64_WriteFile(h, "hello", 5, &got, NULL) && got == 5); w64_CloseHandle(h);
    snprintf(p, sizeof p, "%s/Users/Player/Documents/Marvel's Spider-Man Remastered/settings.dat", save);
    struct stat st; CHECK(stat(p, &st) == 0 && st.st_size == 5);
    CHECK(w64_GetFileAttributesW(W(fn)) != 0xFFFFFFFFu);
    CHECK(w64_DeleteFileW(W(fn)) && w64_GetFileAttributesW(W(fn)) == 0xFFFFFFFFu);
    /* directory listing with a pattern */
    WFDW fd; h = w64_FindFirstFileW(W(GAME "\\asset_archive\\g00s*"), &fd);
    int nfound = 0; if (h != INVALID_HANDLE) { do nfound++; while (w64_FindNextFileW(h, &fd)); w64_FindClose(h); }
    CHECK(nfound == 1);
    h = w64_FindFirstFileW(W(GAME "\\asset_archive\\*"), &fd);
    nfound = 0; if (h != INVALID_HANDLE) { do if (strcmp(U(fd.name), ".") && strcmp(U(fd.name), "..")) nfound++; while (w64_FindNextFileW(h, &fd)); w64_FindClose(h); }
    CHECK(nfound == 2);
    WCHAR cwd[300]; CHECK(w64_GetCurrentDirectoryW(300, cwd) > 0 && !strcmp(U(cwd), GAME));

    /* ---- threads and sync ---- */
    w64_InitializeCriticalSection(&g_cs);
    HANDLE th[4]; for (int i = 0; i < 4; i++) th[i] = w64_CreateThread(NULL, 0, H(th_add), (void *)(uintptr_t)i, 0, NULL);
    CHECK(w64_WaitForMultipleObjects(4, th, TRUE, 10000) == WAIT_OBJECT_0);
    CHECK(g_counter == 80000);
    DWORD code = 0; CHECK(w64_GetExitCodeThread(th[2], &code) && code == 3);
    for (int i = 0; i < 4; i++) w64_CloseHandle(th[i]);
    w64_InitializeSRWLock(&g_srw);
    for (int i = 0; i < 3; i++) th[i] = w64_CreateThread(NULL, 0, H(th_srw), NULL, 0, NULL);
    CHECK(w64_WaitForMultipleObjects(3, th, TRUE, 10000) == WAIT_OBJECT_0 && g_shared == 60000);
    for (int i = 0; i < 3; i++) w64_CloseHandle(th[i]);
    /* auto-reset event wakes one waiter, timeouts */
    g_ev = w64_CreateEventW(NULL, FALSE, FALSE, NULL);
    CHECK(w64_WaitForSingleObject(g_ev, 30) == WAIT_TIMEOUT);
    th[0] = w64_CreateThread(NULL, 0, H(th_wait_event), NULL, 0, NULL);
    w64_Sleep(20); w64_SetEvent(g_ev);
    CHECK(w64_WaitForSingleObject(th[0], 5000) == WAIT_OBJECT_0);
    CHECK(w64_GetExitCodeThread(th[0], &code) && code == WAIT_OBJECT_0);
    CHECK(w64_WaitForSingleObject(g_ev, 0) == WAIT_TIMEOUT);          /* auto-reset consumed it */
    w64_CloseHandle(th[0]);
    /* WaitForMultipleObjects any: returns the signalled index */
    HANDLE evs[3] = { w64_CreateEventW(NULL, TRUE, FALSE, NULL), w64_CreateEventW(NULL, TRUE, FALSE, NULL), w64_CreateEventW(NULL, TRUE, FALSE, NULL) };
    w64_SetEvent(evs[2]); CHECK(w64_WaitForMultipleObjects(3, evs, FALSE, 0) == WAIT_OBJECT_0 + 2);
    w64_ResetEvent(evs[2]); CHECK(w64_WaitForMultipleObjects(3, evs, FALSE, 10) == WAIT_TIMEOUT);
    /* mutex recursion, semaphore counts */
    HANDLE mx = w64_CreateMutexW(NULL, TRUE, NULL);
    CHECK(w64_WaitForSingleObject(mx, 0) == WAIT_OBJECT_0);            /* recursive */
    CHECK(w64_ReleaseMutex(mx) && w64_ReleaseMutex(mx) && !w64_ReleaseMutex(mx));
    HANDLE sem = w64_CreateSemaphoreW(NULL, 1, 2, NULL); LONG prev = -1;
    CHECK(w64_WaitForSingleObject(sem, 0) == WAIT_OBJECT_0 && w64_WaitForSingleObject(sem, 0) == WAIT_TIMEOUT);
    CHECK(w64_ReleaseSemaphore(sem, 2, &prev) && prev == 0 && !w64_ReleaseSemaphore(sem, 1, NULL));
    /* named event: the second create opens the first */
    HANDLE n1 = w64_CreateEventW(NULL, TRUE, FALSE, W("SM_test_event")), n2 = w64_CreateEventW(NULL, TRUE, FALSE, W("SM_test_event"));
    CHECK(w64_GetLastError() == ERROR_ALREADY_EXISTS);
    w64_SetEvent(n1); CHECK(w64_WaitForSingleObject(n2, 0) == WAIT_OBJECT_0);
    /* condition variable */
    w64_InitializeConditionVariable(&g_cv);
    th[0] = w64_CreateThread(NULL, 0, H(th_cv), NULL, 0, NULL);
    w64_Sleep(20); w64_EnterCriticalSection(&g_cs); g_ready = 1; w64_WakeAllConditionVariable(&g_cv); w64_LeaveCriticalSection(&g_cs);
    CHECK(w64_WaitForSingleObject(th[0], 5000) == WAIT_OBJECT_0 && w64_GetExitCodeThread(th[0], &code) && code == 7);
    /* init once, threadpool work */
    static _Atomic uint64_t once; w64_InitOnceExecuteOnce(&once, H(once_fn), NULL, NULL); w64_InitOnceExecuteOnce(&once, H(once_fn), NULL, NULL);
    CHECK(g_once_runs == 1);
    void *wk = w64_CreateThreadpoolWork(H(tp_cb), (void *)5, NULL);
    for (int i = 0; i < 4; i++) w64_SubmitThreadpoolWork(wk);
    w64_CloseThreadpoolWork(wk);                                         /* waits for the queued callbacks */
    CHECK(g_tp_runs == 20);
    /* Sleep and the counters */
    int64_t f = 0, c0, c1; CHECK(w64_QueryPerformanceFrequency(&f) && f == 10000000);
    w64_QueryPerformanceCounter(&c0); uint64_t t0 = w64_GetTickCount64(); w64_Sleep(50); w64_QueryPerformanceCounter(&c1);
    double ms = (c1 - c0) * 1000.0 / f; CHECK(ms >= 49 && ms < 200); CHECK(w64_GetTickCount64() - t0 >= 49);

    /* ---- time ---- */
    ST s1 = { 2026, 12, 0, 10, 4, 5, 6, 789 }; uint64_t ft; ST s2;
    CHECK(w64_SystemTimeToFileTime(&s1, &ft) && w64_FileTimeToSystemTime(&ft, &s2));
    CHECK(s2.y == 2026 && s2.mo == 12 && s2.d == 10 && s2.h == 4 && s2.mi == 5 && s2.s == 6 && s2.ms == 789 && s2.dow == 4);  /* a Thursday */
    ST epoch = { 1970, 1, 0, 1, 0, 0, 0, 0 }; CHECK(w64_SystemTimeToFileTime(&epoch, &ft) && ft == 116444736000000000ull);
    uint64_t nowft; w64_GetSystemTimeAsFileTime(&nowft); ST now; w64_GetSystemTime(&now); CHECK(now.y >= 2026);
    uint16_t dd, dt; CHECK(w64_SystemTimeToFileTime(&s1, &ft) && w64_FileTimeToDosDateTime(&ft, &dd, &dt) && dd == ((46 << 9) | (12 << 5) | 10));
    WCHAR db[64]; CHECK(w64_GetDateFormatW(0x409, 0, &s1, W("yyyy-MM-dd"), db, 64) == 11 && !strcmp(U(db), "2026-12-10"));
    CHECK(w64_GetDateFormatW(0x409, 0, &s1, NULL, db, 64) > 0 && !strcmp(U(db), "12/10/2026"));

    /* ---- strings and locale ---- */
    WCHAR wb[64];
    int n = w64_MultiByteToWideChar(65001, 0, "A\xC3\xA9\xF0\x9F\x95\xB8", -1, wb, 64);       /* A, e-acute, spider emoji, NUL */
    CHECK(n == 5 && wb[0] == 'A' && wb[1] == 0xE9 && wb[2] == 0xD83D && wb[3] == 0xDD78 && wb[4] == 0);
    char mb[64]; CHECK(w64_WideCharToMultiByte(65001, 0, wb, -1, mb, 64, NULL, NULL) == 8 && !strcmp(mb, "A\xC3\xA9\xF0\x9F\x95\xB8"));
    BOOL used = FALSE; CHECK(w64_WideCharToMultiByte(0, 0, wb, -1, mb, 64, NULL, &used) == 4 && (uint8_t)mb[1] == 0xE9 && mb[2] == '?' && used);
    CHECK(w64_MultiByteToWideChar(65001, 0, "abc", 3, NULL, 0) == 3);
    CHECK(w64_MultiByteToWideChar(1252, 0, "\x80", 1, wb, 4) == 1 && wb[0] == 0x20AC);
    CHECK(w64_CompareStringW(0x409, 1, W("ASSET_Archive"), -1, W("asset_archive"), -1) == 2);
    CHECK(w64_CompareStringW(0x409, 0, W("abc"), -1, W("abd"), -1) == 1);
    WCHAR lo[32]; CHECK(w64_LCMapStringW(0x409, 0x100, W("SpIdEr"), -1, lo, 32) == 7 && !strcmp(U(lo), "spider"));
    CHECK(w64_GetLocaleInfoW(0x400, 0x5C /* LOCALE_SNAME */, wb, 64) == 6 && !strcmp(U(wb), "en-US"));
    DWORD cp = 0; CHECK(w64_GetLocaleInfoW(0x400, 0x1004 | 0x20000000, (WCHAR *)&cp, 2) == 2 && cp == 1252);
    CHECK(w64_GetUserDefaultLocaleName(wb, 64) == 6);
    WCHAR msg[256]; CHECK(w64_FormatMessageW(0x1000 | 0x200, 0, 2, 0, msg, 256, NULL) > 0 && strstr(U(msg), "cannot find the file"));
    uint64_t args[2] = { H(W("toc")), 42 };
    CHECK(w64_FormatMessageW(0x400 | 0x2000, H(W("open %1 failed (%2!u!)")), 0, 0, msg, 256, args) > 0 && !strcmp(U(msg), "open toc failed (42)"));
    CHECK(w64_GetEnvironmentVariableW(W("LOCALAPPDATA"), wb, 64) > 0 && !strcmp(U(wb), "C:\\Users\\Player\\AppData\\Local"));
    CHECK(w64_GetEnvironmentVariableW(W("NOPE_NOT_SET"), wb, 64) == 0 && w64_GetLastError() == ERROR_ENVVAR_NOT_FOUND);
    WCHAR ex[256]; CHECK(w64_ExpandEnvironmentStringsW(W("%USERPROFILE%\\Saved Games"), ex, 256) > 0 && !strcmp(U(ex), "C:\\Users\\Player\\Saved Games"));
    CHECK(strstr(U(w64_GetCommandLineW()), "\\Spider-Man.exe\" -nolauncher") != NULL);
    CHECK(w64_MulDiv(10, 3, 4) == 8 && w64_MulDiv(-10, 3, 4) == -8 && w64_MulDiv(1, 1, 0) == -1);   /* 7.5 rounds away from zero */

    /* ---- system ---- */
    struct { DWORD size, major, minor, build, platform; WCHAR csd[128]; uint16_t spmaj, spmin, suite; uint8_t type, res; } vi = { .size = 284 };
    CHECK(w64_GetVersionExW(&vi) && vi.major == 10 && vi.minor == 0 && vi.build == 19045);
    uint64_t mask = w64_VerSetConditionMask(0, 2, 3); mask = w64_VerSetConditionMask(mask, 1, 3); mask = w64_VerSetConditionMask(mask, 4, 3);
    vi.major = 10; vi.minor = 0; vi.build = 18363; CHECK(w64_VerifyVersionInfoW(&vi, 2 | 1 | 4, mask));
    vi.build = 22000; CHECK(!w64_VerifyVersionInfoW(&vi, 2 | 1 | 4, mask));
    DWORD vsz = w64_GetFileVersionInfoSizeW(W("C:\\Windows\\System32\\kernel32.dll"), NULL); CHECK(vsz > 0);
    void *vb = malloc(vsz); CHECK(w64_GetFileVersionInfoW(W("kernel32.dll"), 0, vsz, vb));
    DWORD *fi = NULL; UINT fl = 0; CHECK(w64_VerQueryValueW(vb, W("\\"), (void **)&fi, &fl) && fi[0] == 0xFEEF04BDu && fi[2] == (10u << 16) && (fi[3] >> 16) == 19045);
    CHECK(w64_GetFileVersionInfoSizeW(W("C:\\game\\foo.dll"), NULL) == 0);
    DWORD len = 0; CHECK(!w64_GetLogicalProcessorInformationEx(0, NULL, &len) && len > 0);
    uint8_t *li = malloc(len); CHECK(w64_GetLogicalProcessorInformationEx(0, li, &len));
    int cores = 0; for (DWORD at = 0; at < len; ) { DWORD rel, rsz; memcpy(&rel, li + at, 4); memcpy(&rsz, li + at + 4, 4); if (rel == 0) cores++; at += rsz; if (!rsz) break; }
    CHECK(cores == (int)k32_ncpu());
    struct { DWORD len, load; uint64_t tp, ap, tpf, apf, tv, av, aev; } ms_ = { .len = 64 };
    CHECK(w64_GlobalMemoryStatusEx(&ms_) && ms_.tp > (256ull << 20) && ms_.ap <= ms_.tp);
    WCHAR nm[32]; DWORD nl = 32; CHECK(w64_GetComputerNameW(nm, &nl) && nl == 7 && !strcmp(U(nm), "ANDROID"));
    nl = 32; CHECK(w64_GetUserNameW(nm, &nl) && nl == 7 && !strcmp(U(nm), "Player"));

    {   /* TryAcquireSRWLock* and the package queries (added after the first run found them missing) */
        extern uint8_t w64_TryAcquireSRWLockExclusive(SRW *), w64_TryAcquireSRWLockShared(SRW *);
        extern void w64_ReleaseSRWLockShared(SRW *);
        extern LONG w64_GetCurrentPackageId(uint32_t *, uint8_t *);
        SRW l; w64_InitializeSRWLock(&l); uint32_t n = 99;
        CHECK(w64_TryAcquireSRWLockExclusive(&l) == 1);
        CHECK(w64_TryAcquireSRWLockExclusive(&l) == 0 && w64_TryAcquireSRWLockShared(&l) == 0);
        w64_ReleaseSRWLockExclusive(&l);
        CHECK(w64_TryAcquireSRWLockShared(&l) == 1 && w64_TryAcquireSRWLockShared(&l) == 1);
        CHECK(w64_TryAcquireSRWLockExclusive(&l) == 0);
        w64_ReleaseSRWLockShared(&l); w64_ReleaseSRWLockShared(&l);
        CHECK(w64_TryAcquireSRWLockExclusive(&l) == 1); w64_ReleaseSRWLockExclusive(&l);
        CHECK(w64_GetCurrentPackageId(&n, NULL) == 15700 && n == 0);
    }

    printf("%d checks, %d failed\n", checks, fails);
    char cmd[600]; snprintf(cmd, sizeof cmd, "rm -rf '%s'", tmp); if (system(cmd)) {}
    return fails != 0;
}
