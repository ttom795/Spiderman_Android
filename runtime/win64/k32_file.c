/* Files, directories, paths, async (overlapped) I/O, console handles, pipes,
 * SHGetFolderPathW / SHCreateDirectoryExW.
 *
 * The game sees a Windows layout:
 *   C:\Program Files (x86)\Steam\steamapps\common\Marvel's Spider-Man Remastered  -> game folder
 *   C:\Users\Player\...  (Documents, AppData, Saved Games, Temp)                  -> <save>/Users/Player/...
 *   any other C:\x  -> <save>/drive_c/x,  D:\x -> <save>/drive_d/x
 * Relative paths start from the current directory (the game folder at start).
 * Host components are matched case-insensitively against what exists, with a
 * per-directory listing cache (checked against the directory's mtime, and
 * dropped when this file creates or removes entries).
 *
 * Overlapped reads/writes (FILE_FLAG_OVERLAPPED) really run in the background
 * on I/O threads: ReadFile returns FALSE / ERROR_IO_PENDING, the event is set
 * and ReadFileEx completion routines are queued as APCs when done. */
#define K32_INTERNAL
#include "k32.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <errno.h>
#include <time.h>
#include <sys/socket.h>
#include <fcntl.h>
#include <dirent.h>
#include <unistd.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <fnmatch.h>
#include <stdatomic.h>

const char k32_win_game_dir[] = "C:\\Program Files (x86)\\Steam\\steamapps\\common\\Marvel's Spider-Man Remastered";
#define WIN_USER "C:\\Users\\Player"
static char g_game[1024], g_save[1024];
static char g_cwd[1024];                     /* Windows form, no trailing backslash */
static pthread_mutex_t g_cwd_lock = PTHREAD_MUTEX_INITIALIZER;

/* ------------------------------------------------------------ helpers */
size_t k32_w_to_utf8(const WCHAR *w, char *out, size_t n) {
    size_t k = 0;
    if (!w) { if (n) out[0] = 0; return 0; }
    while (*w && k + 4 < n) {
        uint32_t c = *w++;
        if (c >= 0xD800 && c < 0xDC00 && *w >= 0xDC00 && *w < 0xE000) c = 0x10000 + ((c - 0xD800) << 10) + (*w++ - 0xDC00);
        if (c < 0x80) out[k++] = (char)c;
        else if (c < 0x800) { out[k++] = (char)(0xC0 | c >> 6); out[k++] = (char)(0x80 | (c & 63)); }
        else if (c < 0x10000) { out[k++] = (char)(0xE0 | c >> 12); out[k++] = (char)(0x80 | (c >> 6 & 63)); out[k++] = (char)(0x80 | (c & 63)); }
        else { out[k++] = (char)(0xF0 | c >> 18); out[k++] = (char)(0x80 | (c >> 12 & 63)); out[k++] = (char)(0x80 | (c >> 6 & 63)); out[k++] = (char)(0x80 | (c & 63)); }
    }
    out[k] = 0; return k;
}
size_t k32_utf8_to_w(const char *s, WCHAR *out, size_t n) {
    size_t k = 0; const unsigned char *p = (const unsigned char *)s;
    while (*p && k + 2 < n) {
        uint32_t c = *p++;
        if (c >= 0xF0 && p[0] && p[1] && p[2]) { c = (c & 7) << 18 | (p[0] & 63) << 12 | (p[1] & 63) << 6 | (p[2] & 63); p += 3; }
        else if (c >= 0xE0 && p[0] && p[1]) { c = (c & 15) << 12 | (p[0] & 63) << 6 | (p[1] & 63); p += 2; }
        else if (c >= 0xC0 && p[0]) { c = (c & 31) << 6 | (p[0] & 63); p += 1; }
        if (c >= 0x10000) { c -= 0x10000; out[k++] = (WCHAR)(0xD800 + (c >> 10)); out[k++] = (WCHAR)(0xDC00 + (c & 0x3FF)); }
        else out[k++] = (WCHAR)c;
    }
    out[k++] = 0; return k;
}
/* ANSI (CP1252) names from the A functions -> UTF-8 */
static const uint16_t k_cp1252_80[32] = { 0x20AC,0x81,0x201A,0x192,0x201E,0x2026,0x2020,0x2021,0x2C6,0x2030,0x160,0x2039,0x152,0x8D,0x17D,0x8F,
    0x90,0x2018,0x2019,0x201C,0x201D,0x2022,0x2013,0x2014,0x2DC,0x2122,0x161,0x203A,0x153,0x9D,0x17E,0x178 };
static void a_to_utf8(const char *a, char *out, size_t n) {
    WCHAR w[1024]; size_t k = 0;
    for (const unsigned char *p = (const unsigned char *)a; *p && k < 1023; p++) w[k++] = *p >= 0x80 && *p < 0xA0 ? k_cp1252_80[*p - 0x80] : *p;
    w[k] = 0; k32_w_to_utf8(w, out, n);
}
uint64_t k32_filetime_from_unix(int64_t sec, long nsec) { return (uint64_t)(sec + 11644473600LL) * 10000000ull + (uint64_t)nsec / 100; }
static void ft_put(DWORD *lo_hi, uint64_t ft) { lo_hi[0] = (DWORD)ft; lo_hi[1] = (DWORD)(ft >> 32); }
static DWORD err_from_errno(int e) {
    switch (e) {
    case ENOENT: return ERROR_FILE_NOT_FOUND;
    case ENOTDIR: return ERROR_PATH_NOT_FOUND;
    case EACCES: case EPERM: case EROFS: return ERROR_ACCESS_DENIED;
    case EEXIST: return ERROR_ALREADY_EXISTS;
    case ENOTEMPTY: return ERROR_DIR_NOT_EMPTY;
    case ENOSPC: return ERROR_DISK_FULL;
    case EMFILE: case ENFILE: return 4u;      /* ERROR_TOO_MANY_OPEN_FILES */
    case EISDIR: return ERROR_ACCESS_DENIED;
    default: return 31u;                      /* ERROR_GEN_FAILURE */
    }
}

/* ------------------------------------------------------- directory cache */
typedef struct { char dir[1024]; char *names; size_t len; struct timespec mt; int used; } DirCache;
#define NDC 64
static DirCache g_dc[NDC]; static int g_dc_clock;
static pthread_mutex_t g_dc_lock = PTHREAD_MUTEX_INITIALIZER;
void k32_dircache_forget(const char *dir) {
    pthread_mutex_lock(&g_dc_lock);
    for (int i = 0; i < NDC; i++) if (g_dc[i].names && !strcmp(g_dc[i].dir, dir)) { free(g_dc[i].names); g_dc[i].names = NULL; }
    pthread_mutex_unlock(&g_dc_lock);
}
static void forget_parent(const char *host) {
    char d[1024]; snprintf(d, sizeof d, "%s", host);
    char *s = strrchr(d, '/'); if (!s) return; if (s == d) s[1] = 0; else *s = 0;
    k32_dircache_forget(d);
}
/* Find `comp` in host dir `dir` ignoring case; rewrites comp with the real spelling. */
static int dir_lookup_ci(const char *dir, char *comp, size_t cn) {
    struct stat st;
    if (stat(dir, &st) || !S_ISDIR(st.st_mode)) return 0;
    pthread_mutex_lock(&g_dc_lock);
    DirCache *dc = NULL;
    for (int i = 0; i < NDC; i++) if (g_dc[i].names && !strcmp(g_dc[i].dir, dir)) { dc = &g_dc[i]; break; }
    if (dc && (dc->mt.tv_sec != st.st_mtim.tv_sec || dc->mt.tv_nsec != st.st_mtim.tv_nsec)) { free(dc->names); dc->names = NULL; dc = NULL; }
    if (!dc) {
        int v = 0; for (int i = 1; i < NDC; i++) if (!g_dc[i].names || g_dc[i].used < g_dc[v].used) { v = i; if (!g_dc[i].names) break; }
        dc = &g_dc[v]; free(dc->names); dc->names = NULL; dc->len = 0;
        DIR *d = opendir(dir);
        size_t cap = 0;
        if (d) {
            struct dirent *e;
            while ((e = readdir(d))) {
                size_t l = strlen(e->d_name) + 1;
                if (dc->len + l > cap) { cap = (cap + l) * 2; dc->names = realloc(dc->names, cap); }
                memcpy(dc->names + dc->len, e->d_name, l); dc->len += l;
            }
            closedir(d);
        }
        if (!dc->names) dc->names = calloc(1, 1);
        snprintf(dc->dir, sizeof dc->dir, "%s", dir); dc->mt = st.st_mtim;
    }
    dc->used = ++g_dc_clock;
    int hit = 0;
    for (size_t o = 0; o < dc->len; o += strlen(dc->names + o) + 1)
        if (!strcasecmp(dc->names + o, comp)) { snprintf(comp, cn, "%s", dc->names + o); hit = 1; break; }
    pthread_mutex_unlock(&g_dc_lock);
    return hit;
}

/* ------------------------------------------------------------ path mapping */
/* Normalise a Windows path: absolute "X:\a\b" with no ".", "..", "/" or "\\". */
void k32_win_full_path(const char *win, char *out, size_t n) {
    char tmp[2048]; size_t k = 0;
    const char *p = win;
    if (!strncmp(p, "\\\\?\\", 4) || !strncmp(p, "//?/", 4)) p += 4;
    if (p[0] && p[1] == ':') { tmp[k++] = (char)(p[0] & ~0x20); tmp[k++] = ':'; p += 2; if (*p != '\\' && *p != '/') {   /* "C:rel" */
            pthread_mutex_lock(&g_cwd_lock); k = (size_t)snprintf(tmp, sizeof tmp, "%s\\", g_cwd); pthread_mutex_unlock(&g_cwd_lock); } }
    else if (*p == '\\' || *p == '/') { tmp[k++] = 'C'; tmp[k++] = ':'; }
    else { pthread_mutex_lock(&g_cwd_lock); k = (size_t)snprintf(tmp, sizeof tmp, "%s\\", g_cwd); pthread_mutex_unlock(&g_cwd_lock); }
    for (; *p && k < sizeof tmp - 1; p++) tmp[k++] = *p == '/' ? '\\' : *p;
    tmp[k] = 0;
    /* split into components after "X:" and rebuild */
    char res[2048]; size_t r = 2; res[0] = tmp[0]; res[1] = ':';
    char *s = tmp + 2;
    while (*s) {
        while (*s == '\\') s++;
        if (!*s) break;
        char *e = strchr(s, '\\'); size_t l = e ? (size_t)(e - s) : strlen(s);
        if (l == 1 && s[0] == '.') {}
        else if (l == 2 && s[0] == '.' && s[1] == '.') { while (r > 2 && res[r - 1] != '\\') r--; if (r > 2) r--; }
        else {
            /* Windows drops trailing dots and spaces of a component */
            while (l > 0 && (s[l - 1] == '.' || s[l - 1] == ' ')) l--;
            if (l && r + l + 1 < sizeof res) { res[r++] = '\\'; memcpy(res + r, s, l); r += l; }
        }
        s += e ? (size_t)(e - s) : strlen(s);
    }
    if (r == 2) res[r++] = '\\';
    res[r] = 0;
    snprintf(out, n, "%s", res);
}
static int starts_ci(const char *s, const char *pre, size_t *len) {
    size_t l = strlen(pre);
    if (strncasecmp(s, pre, l) || (s[l] && s[l] != '\\')) return 0;
    *len = l; return 1;
}
int k32_host_path(const char *win, char *out, size_t n) {
    char full[2048]; k32_win_full_path(win, full, sizeof full);
    const char *root; size_t pl; char drv[1100];
    if (starts_ci(full, k32_win_game_dir, &pl)) root = g_game;
    else if (starts_ci(full, WIN_USER, &pl)) { snprintf(drv, sizeof drv, "%s/Users/Player", g_save); root = drv; }
    else { snprintf(drv, sizeof drv, "%s/drive_%c", g_save, full[0] | 0x20); root = drv; pl = 2; }
    const char *rel = full + pl;
    char path[2048]; size_t on = (size_t)snprintf(path, sizeof path, "%s", root);
    int found = 1;
    struct stat st;
    while (*rel) {
        while (*rel == '\\') rel++;
        if (!*rel) break;
        const char *e = strchr(rel, '\\'); size_t l = e ? (size_t)(e - rel) : strlen(rel);
        char comp[512]; if (l >= sizeof comp) l = sizeof comp - 1;
        memcpy(comp, rel, l); comp[l] = 0;
        if (found) {
            char probe[2600]; snprintf(probe, sizeof probe, "%s/%s", path, comp);
            if (lstat(probe, &st) != 0 && !dir_lookup_ci(path, comp, sizeof comp)) found = 0;
        }
        on += (size_t)snprintf(path + on, sizeof path - on, "/%s", comp);
        rel += l;
    }
    snprintf(out, n, "%s", path);
    return found && stat(out, &st) == 0;
}
static void mkdirs(const char *p) {
    char t[2048]; snprintf(t, sizeof t, "%s", p);
    for (char *s = t + 1; *s; s++) if (*s == '/') { *s = 0; mkdir(t, 0775); *s = '/'; }
    mkdir(t, 0775);
}
void k32_file_init(const char *game_dir, const char *save_dir) {
    snprintf(g_game, sizeof g_game, "%s", game_dir);
    snprintf(g_save, sizeof g_save, "%s", save_dir);
    snprintf(g_cwd, sizeof g_cwd, "%s", k32_win_game_dir);
    char p[1200];
    static const char *const DIRS[] = { "Users/Player/Documents", "Users/Player/AppData/Local/Temp", "Users/Player/AppData/Roaming",
                                        "Users/Player/Saved Games", "drive_c/Windows/System32" };
    for (unsigned i = 0; i < sizeof DIRS / sizeof *DIRS; i++) { snprintf(p, sizeof p, "%s/%s", g_save, DIRS[i]); mkdirs(p); }
}
static int host_of_w(LPCWSTR w, char *host, size_t n) { char u[2048]; k32_w_to_utf8(w, u, sizeof u); return k32_host_path(u, host, n); }
static int host_of_a(LPCSTR a, char *host, size_t n) { char u[2048]; a_to_utf8(a, u, sizeof u); return k32_host_path(u, host, n); }

/* --------------------------------------------------------- console / std */
static HANDLE g_std[3];
static HANDLE std_handle(int which) {           /* -10 in, -11 out, -12 err */
    int i = -10 - which;
    if (i < 0 || i > 2) return INVALID_HANDLE_VALUE;
    if (!g_std[i]) { K32Obj *o = k32_obj_new(OT_CONSOLE); o->std_kind = which; o->refs = 1 << 30; g_std[i] = k32_handle_new(o); }
    return g_std[i];
}
HANDLE w64_GetStdHandle(DWORD which) { return std_handle((int)which); }
BOOL w64_SetStdHandle(DWORD which, HANDLE h) { int i = -10 - (int)which; if (i < 0 || i > 2) return FALSE; g_std[i] = h; return TRUE; }
static void console_out(const char *buf, size_t n) {
    char line[1024]; size_t k = n < sizeof line - 1 ? n : sizeof line - 1;
    memcpy(line, buf, k); while (k && (line[k - 1] == '\n' || line[k - 1] == '\r')) k--; line[k] = 0;
    if (k) w64_log("[console] %s", line);
}
BOOL w64_WriteConsoleA(HANDLE h, const char *buf, DWORD n, DWORD *wr, void *r) { (void)h; (void)r; console_out(buf, n); if (wr) *wr = n; return TRUE; }
BOOL w64_WriteConsoleW(HANDLE h, const WCHAR *buf, DWORD n, DWORD *wr, void *r) {
    (void)h; (void)r; WCHAR t[1024]; DWORD k = n < 1023 ? n : 1023; memcpy(t, buf, k * 2); t[k] = 0;
    char u[3072]; size_t l = k32_w_to_utf8(t, u, sizeof u); console_out(u, l); if (wr) *wr = n; return TRUE;
}
BOOL w64_GetConsoleMode(HANDLE h, DWORD *m) { (void)h; if (m) *m = 0; K32_ERR(ERROR_INVALID_HANDLE); return FALSE; }
BOOL w64_ReadConsoleW(HANDLE h, void *b, DWORD n, DWORD *rd, void *c) { (void)h; (void)b; (void)n; (void)c; if (rd) *rd = 0; K32_ERR(ERROR_INVALID_HANDLE); return FALSE; }
BOOL w64_SetConsoleCtrlHandler(uint64_t fn, BOOL add) { (void)fn; (void)add; return TRUE; }
UINT w64_GetConsoleCP(void) { return 437; }

/* ------------------------------------------------------------ file objects */
void k32_file_close(K32Obj *o) {
    /* wait for background I/O on this handle before closing the descriptor */
    while (atomic_load(&o->io_pending)) { struct timespec ts = { 0, 1000000 }; nanosleep(&ts, NULL); }
    if (o->fd >= 0) close(o->fd);
    if (o->delete_on_close && o->host_path) { if (o->is_dir) rmdir(o->host_path); else unlink(o->host_path); forget_parent(o->host_path); }
    free(o->host_path);
}
static K32Obj *file_obj(HANDLE h) {
    K32Obj *o = k32_handle_get(h);
    if (!o || (o->type != OT_FILE && o->type != OT_CONSOLE)) { K32_ERR(ERROR_INVALID_HANDLE); return NULL; }
    return o;
}
#define GENERIC_READ  0x80000000u
#define GENERIC_WRITE 0x40000000u
#define FILE_FLAG_OVERLAPPED 0x40000000u
#define FILE_FLAG_DELETE_ON_CLOSE 0x04000000u
#define FILE_FLAG_BACKUP_SEMANTICS 0x02000000u
void *rt64_lowlod_open(const char *host); uint64_t rt64_lowlod_size(void *va); ssize_t rt64_lowlod_read(void *va, void *buf, size_t n, uint64_t off);
int rt64_prefs_seen;   /* 0.1.111: set once the game first opens its user prefs save (the lobby is starting): stub_bink_imports.c skips videos before it */
static HANDLE create_file(const char *host, int exists, DWORD access, DWORD disp, DWORD flags) {
    if (!rt64_prefs_seen && strstr(host, "userprefs")) rt64_prefs_seen = 1;
    struct stat st;
    int isdir = exists && stat(host, &st) == 0 && S_ISDIR(st.st_mode);
    if (isdir && !(flags & FILE_FLAG_BACKUP_SEMANTICS)) { K32_ERR(ERROR_ACCESS_DENIED); return INVALID_HANDLE_VALUE; }
    int want_w = (access & (GENERIC_WRITE | 0x10000000u /*GENERIC_ALL*/ | 0x2u /*FILE_WRITE_DATA*/ | 0x4u /*APPEND*/ | 0x10000u /*DELETE*/)) != 0;
    int want_r = (access & (GENERIC_READ | 0x10000000u | 0x1u /*FILE_READ_DATA*/)) != 0 || !want_w;
    int fl = O_CLOEXEC | (isdir ? O_RDONLY | O_DIRECTORY : want_r && want_w ? O_RDWR : want_w ? O_WRONLY : O_RDONLY);
    DWORD after = 0;
    switch (disp) {
    case 1: if (exists) { K32_ERR(ERROR_FILE_EXISTS); return INVALID_HANDLE_VALUE; } fl |= O_CREAT | O_EXCL; break;   /* CREATE_NEW */
    case 2: fl |= O_CREAT | O_TRUNC; if (exists) after = ERROR_ALREADY_EXISTS; break;                                  /* CREATE_ALWAYS */
    case 3: if (!exists) { char d[2048]; snprintf(d, sizeof d, "%s", host); char *s = strrchr(d, '/'); if (s) *s = 0;
                K32_ERR(s && stat(d, &st) == 0 ? ERROR_FILE_NOT_FOUND : ERROR_PATH_NOT_FOUND); return INVALID_HANDLE_VALUE; } break; /* OPEN_EXISTING */
    case 4: fl |= O_CREAT; if (exists) after = ERROR_ALREADY_EXISTS; break;                                            /* OPEN_ALWAYS */
    case 5: if (!exists) { K32_ERR(ERROR_FILE_NOT_FOUND); return INVALID_HANDLE_VALUE; } fl |= O_TRUNC; break;          /* TRUNCATE_EXISTING */
    default: K32_ERR(ERROR_INVALID_PARAMETER); return INVALID_HANDLE_VALUE;
    }
    if ((fl & O_CREAT) && (fl & O_ACCMODE) == O_RDONLY) fl = (fl & ~O_ACCMODE) | O_RDWR;
    int fd = open(host, fl, 0664);
    if (fd < 0 && (fl & O_ACCMODE) == O_RDWR && (errno == EACCES || errno == EROFS) && !(fl & O_CREAT)) fd = open(host, (fl & ~O_ACCMODE) | O_RDONLY);
    if (fd < 0) { K32_ERR(err_from_errno(errno)); return INVALID_HANDLE_VALUE; }
    if (fl & O_CREAT) forget_parent(host);
    K32Obj *o = k32_obj_new(OT_FILE);
    o->fd = fd; o->overlapped = (flags & FILE_FLAG_OVERLAPPED) != 0; o->delete_on_close = (flags & FILE_FLAG_DELETE_ON_CLOSE) != 0;
    o->host_path = strdup(host); o->is_dir = isdir;
    if (!isdir && (fl & O_ACCMODE) == O_RDONLY) o->varch = rt64_lowlod_open(host);
    if (!isdir && (fl & O_ACCMODE) == O_RDONLY && strstr(host, "asset_archive")) o->nocache = 1;
    HANDLE h = k32_handle_new(o);
    K32_ERR(after);
    return h;
}
/* The game's pipeline-state list (cache.pso, 10,937 entries in the game folder, and the copy it saves
 * in AppData): at start-up it builds every pipeline on it in the background. Through vkd3d-proton
 * (DXIL -> SPIR-V) and Turnip each build costs CPU memory, and on a 3.6 GB phone the first minute of
 * building filled the 2 GB of zRAM until Android killed the game. Without the list the game builds
 * pipelines when they are first used. RT64_PSO_PRECOMPILE=1 lets it read the list. */
static int skip_pso_list(const char *u, DWORD access) {
    static int allow = -1;
    if (allow < 0) allow = getenv("RT64_PSO_PRECOMPILE") != NULL;
    if (allow) return 0;
    const char *b = u + strlen(u);
    while (b > u && b[-1] != '\\' && b[-1] != '/') b--;
    return !strcasecmp(b, "cache.pso");
}
int rt64_ds4_open(const char *path);   /* ds4.c: the virtual DualShock 4 (-1: not our device) */
HANDLE w64_CreateFileW(LPCWSTR name, DWORD access, DWORD share, void *sa, DWORD disp, DWORD flags, HANDLE tmpl) {
    (void)share; (void)sa; (void)tmpl;
    char u[2048]; k32_w_to_utf8(name, u, sizeof u);
    if (!strncasecmp(u, "\\\\?\\hid#", 8)) {                 /* a HID device interface path (libScePad) */
        int fd = rt64_ds4_open(u);
        if (fd < 0) { w64_log("file: open device %s -> not found", u); K32_ERR(ERROR_FILE_NOT_FOUND); return INVALID_HANDLE_VALUE; }
        K32Obj *o = k32_obj_new(OT_FILE);
        o->fd = fd; o->stream = 1; o->overlapped = (flags & FILE_FLAG_OVERLAPPED) != 0;
        return k32_handle_new(o);
    }
    if (!strncmp(u, "\\\\.\\", 4)) { K32_ERR(ERROR_FILE_NOT_FOUND); return INVALID_HANDLE_VALUE; }   /* devices */
    if (skip_pso_list(u, access)) {
        /* the list is never read back, so the game's rewrites of it (a few MB to the SD card each time
         * it meets new pipelines, i.e. on menu input) go to /dev/null */
        if (access & 0x40000000u) return create_file("/dev/null", 1, access, 3 /* OPEN_EXISTING */, flags & ~(FILE_FLAG_OVERLAPPED | FILE_FLAG_DELETE_ON_CLOSE));
        static int said; if (!said++) w64_log("file: read %s -> skipped (pipelines are built when first used instead of all at start-up)", u);
        K32_ERR(ERROR_FILE_NOT_FOUND); return INVALID_HANDLE_VALUE;
    }
    char host[2048]; int ex = k32_host_path(u, host, sizeof host);
    HANDLE h = create_file(host, ex, access, disp, flags);
    /* every open the game makes is worth a line in log.txt on the phone: which data it wants, and where it looked */
    w64_log("file: %s %s -> %s%s", (access & 0x40000000u) ? "write" : "read", u, host,
            h == INVALID_HANDLE_VALUE ? "  (not found)" : "");
    return h;
}
HANDLE w64_CreateFileA(LPCSTR name, DWORD access, DWORD share, void *sa, DWORD disp, DWORD flags, HANDLE tmpl) {
    (void)share; (void)sa; (void)tmpl;
    if (!strncmp(name, "\\\\.\\", 4)) { K32_ERR(ERROR_FILE_NOT_FOUND); return INVALID_HANDLE_VALUE; }
    if (skip_pso_list(name, access)) {
        /* the list is never read back, so the game's rewrites of it (a few MB to the SD card each time
         * it meets new pipelines, i.e. on menu input) go to /dev/null */
        if (access & 0x40000000u) return create_file("/dev/null", 1, access, 3 /* OPEN_EXISTING */, flags & ~(FILE_FLAG_OVERLAPPED | FILE_FLAG_DELETE_ON_CLOSE));
        static int said; if (!said++) w64_log("file: read %s -> skipped (pipelines are built when first used instead of all at start-up)", name);
        K32_ERR(ERROR_FILE_NOT_FOUND); return INVALID_HANDLE_VALUE;
    }
    char host[2048]; int ex = host_of_a(name, host, sizeof host);
    HANDLE h = create_file(host, ex, access, disp, flags);
    w64_log("file: %s %s -> %s%s", (access & 0x40000000u) ? "write" : "read", name, host,
            h == INVALID_HANDLE_VALUE ? "  (not found)" : "");
    return h;
}

/* ------------------------------------------------------------- async I/O */
typedef struct { ULONG_PTR Internal, InternalHigh; DWORD Offset, OffsetHigh; HANDLE hEvent; } OVERLAPPED;
#define STATUS_PENDING 0x103u
#define STATUS_END_OF_FILE 0xC0000011u
typedef struct IoReq { struct IoReq *next; K32Obj *f; int write; void *buf; DWORD len; uint64_t off; OVERLAPPED *ov; uint64_t completion; K32Thread *thread; } IoReq;
static IoReq *g_io_head, *g_io_tail;
static pthread_mutex_t g_io_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_io_cv = PTHREAD_COND_INITIALIZER;
static int g_io_started;
/* Windows ReadFile/WriteFile transfer everything unless EOF (or an error):
 * loop over short reads/writes. off < 0: at the current position. */
void rt64_pf_will_overwrite(void *p, size_t n);   /* core/virt.c */
/* fstat with the size the game should see (archives read through game_lowlod.c are bigger than on disk) */
static int ofstat(K32Obj *o, struct stat *st) {
    if (fstat(o->fd, st)) return -1;
    if (o->varch) { st->st_size = (off_t)rt64_lowlod_size(o->varch); st->st_blocks = (st->st_size + 511) / 512; }
    return 0;
}
/* 0.1.137: large reads into page-file memory go into the page file itself. TJ's 0.1.136 log (896b3cfc): the three
 * I/O threads read 40-124k pages each per 20 s back from storage while loading (15-50k in play) and the game's
 * 680 MB file-system area had up to 298 MB come back into memory in 20 s. A read into a page-file page that is
 * not in memory first makes the kernel read the page's OLD contents back from the page file, only for the read to
 * overwrite them. Written with pwrite() at the page's place in the file instead, whole pages are put in the cache
 * without reading anything (the game's mapping shares those cache pages, so it sees the data at once). The data
 * goes through a 1 MB buffer per thread; the partial pages at either end are read as before. Reads of 128 KB or
 * more; RT64_PF_DIRECT=0 turns it off.
 * 0.1.139: reads of 32 KB or more (16 KB of whole pages). TJ's 0.1.138 log: the archive reads (8-15 MB/s, all of
 * 64 KB or more) almost never reached this path (0.0-0.1 MB/s), and every page-file fault there read 60-230 pages
 * around it from storage, so one smaller read into a cold buffer cost far more than its own size. */
_Atomic unsigned long long rt64_io_pfdirect;
int rt64_pf_span(const void *p, size_t n, int *fd, int64_t *foff);    /* core/virt.c */
typedef ssize_t (*SrcRead)(void *ctx, void *dst, size_t n, uint64_t pos);
static ssize_t src_fd(void *ctx, void *dst, size_t n, uint64_t pos) {
    int fd = (int)(intptr_t)ctx; size_t d = 0;
    while (d < n) {
        ssize_t r = pread(fd, (char *)dst + d, n - d, (off_t)(pos + d));
        if (r < 0) { if (errno == EINTR) continue; return d ? (ssize_t)d : -1; }
        if (r == 0) break;
        d += (size_t)r;
    }
    return (ssize_t)d;
}
static ssize_t src_va(void *ctx, void *dst, size_t n, uint64_t pos) { return rt64_lowlod_read(ctx, dst, n, pos); }
static int pf_direct_on(void) { static int v = -1; if (v < 0) { const char *e = getenv("RT64_PF_DIRECT"); v = !(e && *e == '0'); } return v; }
#define PF_BOUNCE (1u << 20)
static __thread uint8_t *t_pf_bounce;
/* bytes read, -1 on an error before anything was read, -2: not page-file memory (read it the usual way) */
static ssize_t pf_read(SrcRead src, void *ctx, void *buf, size_t n, uint64_t pos) {
    if (!pf_direct_on() || n < (32u << 10)) return -2;
    uintptr_t b = (uintptr_t)buf, lo = (b + 4095) & ~(uintptr_t)4095, hi = (b + n) & ~(uintptr_t)4095;
    if (hi <= lo || hi - lo < (16u << 10)) return -2;
    int pfd; int64_t foff;
    if (!rt64_pf_span(buf, n, &pfd, &foff)) return -2;
    if (!t_pf_bounce && !(t_pf_bounce = malloc(PF_BOUNCE))) return -2;
    size_t done = 0, mid_end = hi - b;
    if (lo > b) {                                         /* the partial first page */
        ssize_t r = src(ctx, buf, lo - b, pos);
        if (r < 0) return -1;
        done = (size_t)r;
        if (done < lo - b) return (ssize_t)done;
    }
    while (done < mid_end) {
        size_t c = mid_end - done < PF_BOUNCE ? mid_end - done : PF_BOUNCE;
        ssize_t r = src(ctx, t_pf_bounce, c, pos + done);
        if (r < 0) return done ? (ssize_t)done : -1;
        if (r == 0) return (ssize_t)done;
        size_t w = 0;
        while (w < (size_t)r) {
            ssize_t k = pwrite(pfd, t_pf_bounce + w, (size_t)r - w, (off_t)(foff + (int64_t)(done + w)));
            if (k < 0 && errno == EINTR) continue;
            if (k <= 0) { memcpy((char *)buf + done + w, t_pf_bounce + w, (size_t)r - w); w = (size_t)r; break; }   /* the file refused: copy as before */
            w += (size_t)k;
            atomic_fetch_add_explicit(&rt64_io_pfdirect, (unsigned long long)k, memory_order_relaxed);
        }
        done += (size_t)r;
        if ((size_t)r < c) return (ssize_t)done;          /* end of file */
    }
    if (done < n) {                                       /* the partial last page */
        ssize_t r = src(ctx, (char *)buf + done, n - done, pos + done);
        if (r > 0) done += (size_t)r;
    }
    return (ssize_t)done;
}
/* a read through game_lowlod.c: off < 0 reads at the descriptor's position and moves it */
/* 0.1.140: system calls that write into the game's memory pin page-file memory first (core/virt.c: managed
 * chunks may be write-protected, and the kernel cannot take that fault for us) */
int rt64_pf_pin(void *p, size_t n, int overwrite);
void rt64_pf_unpin(void *p, size_t n);
static ssize_t va_read0(K32Obj *o, void *buf, size_t n, off_t off);
static ssize_t va_read(K32Obj *o, void *buf, size_t n, off_t off) {
    /* the read fills the whole buffer only if the file has that many bytes from there (else what lies past its end
     * keeps its old contents, as on Windows): only then may the old contents be thrown away beforehand */
    off_t at = off >= 0 ? off : lseek(o->fd, 0, SEEK_CUR);
    int fills = at >= 0 && (uint64_t)at + n <= rt64_lowlod_size(o->varch);
    int pin = rt64_pf_pin(buf, n, fills);
    ssize_t r = va_read0(o, buf, n, off);
    if (pin) rt64_pf_unpin(buf, n);
    return r;
}
static ssize_t va_read0(K32Obj *o, void *buf, size_t n, off_t off) {
    rt64_pf_will_overwrite(buf, n);
    int cur = off < 0;
    if (cur) off = lseek(o->fd, 0, SEEK_CUR);
    if (off < 0) return -1;
    ssize_t r = pf_read(src_va, o->varch, buf, n, (uint64_t)off);
    if (r == -2) r = rt64_lowlod_read(o->varch, buf, n, (uint64_t)off);
    if (cur && r > 0) lseek(o->fd, off + r, SEEK_SET);
    return r;
}
/* 0.1.114: archive data leaves the file cache once it is read. On a 3.6 GB phone the game's own memory
 * (page-file pages, core/virt.c) and the archive data it streams sit on the same kernel list of file
 * pages; every MB streamed in pushed a MB of the game's memory out, which the game then read back from
 * flash (0.1.113 log: 10-16k pages/s read back, main thread stuck in page faults during the freezes).
 * The game copies what it reads into its own buffers and does not read the same archive bytes again,
 * so keeping them cached only costs RAM. Reads of 64 KB or more; RT64_IO_NOCACHE=0 turns it off. */
_Atomic unsigned long long rt64_io_dropped, rt64_io_read;
/* 0.1.139: before each archive read: the kernel's read-ahead on or off for that file, as core/virt.c's
 * rt64_pf_ra_window has it for this 20 s window (POSIX_FADV_RANDOM: only the bytes asked for are read) */
extern _Atomic int rt64_arch_rand;
void rt64_io_ra(int fd) { posix_fadvise(fd, 0, 0, atomic_load_explicit(&rt64_arch_rand, memory_order_relaxed) ? POSIX_FADV_RANDOM : POSIX_FADV_NORMAL); }
void rt64_io_nocache(int fd, int64_t off, size_t n) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("RT64_IO_NOCACHE"); on = !(e && *e == '0'); }
    atomic_fetch_add_explicit(&rt64_io_read, n, memory_order_relaxed);
    if (!on || n < (64u << 10) || off < 0) return;
    if (!posix_fadvise(fd, (off_t)off, (off_t)n, POSIX_FADV_DONTNEED))
        atomic_fetch_add_explicit(&rt64_io_dropped, n, memory_order_relaxed);
}
static ssize_t io_full_nc0(int fd, void *buf, size_t n, int wr, off_t off, int nocache);
static ssize_t io_full_nc(int fd, void *buf, size_t n, int wr, off_t off, int nocache) {
    int fills = 0;
    if (!wr && n >= (32u << 10)) {                        /* a regular file with n bytes from there: see va_read */
        struct stat st; off_t at = off >= 0 ? off : lseek(fd, 0, SEEK_CUR);
        fills = at >= 0 && !fstat(fd, &st) && S_ISREG(st.st_mode) && at + (off_t)n <= st.st_size;
    }
    int pin = !wr && rt64_pf_pin(buf, n, fills);
    ssize_t r = io_full_nc0(fd, buf, n, wr, off, nocache);
    if (pin) rt64_pf_unpin(buf, n);
    return r;
}
static ssize_t io_full_nc0(int fd, void *buf, size_t n, int wr, off_t off, int nocache) {
    size_t done = 0;
    off_t start = off;
    if (!wr && nocache && off < 0) start = lseek(fd, 0, SEEK_CUR);
    if (!wr && nocache) rt64_io_ra(fd);
    if (!wr) rt64_pf_will_overwrite(buf, n);
    if (!wr) {                                            /* 0.1.137: into page-file memory, through the file */
        off_t pos = off >= 0 ? off : lseek(fd, 0, SEEK_CUR);
        ssize_t r = pos >= 0 ? pf_read(src_fd, (void *)(intptr_t)fd, buf, n, (uint64_t)pos) : -2;
        if (r != -2) {
            if (off < 0 && r > 0) lseek(fd, pos + (off_t)r, SEEK_SET);
            if (nocache && r > 0) rt64_io_nocache(fd, (int64_t)pos, (size_t)r);
            return r;
        }
    }
    while (done < n) {
        ssize_t r = off >= 0 ? (wr ? pwrite(fd, (char *)buf + done, n - done, off + (off_t)done) : pread(fd, (char *)buf + done, n - done, off + (off_t)done))
                             : (wr ? write(fd, (char *)buf + done, n - done) : read(fd, (char *)buf + done, n - done));
        if (r < 0) { if (errno == EINTR) continue; return done ? (ssize_t)done : -1; }
        if (r == 0) break;                            /* EOF */
        done += (size_t)r;
    }
    if (!wr && nocache && done) rt64_io_nocache(fd, (int64_t)start, done);
    return (ssize_t)done;
}
/* device sockets: one message per call (a HID read returns one report) */
static ssize_t io_msg0(int fd, void *buf, size_t n, int wr);
static ssize_t io_msg(int fd, void *buf, size_t n, int wr) {
    int pin = !wr && rt64_pf_pin(buf, n, 0);
    ssize_t r = io_msg0(fd, buf, n, wr);
    if (pin) rt64_pf_unpin(buf, n);
    return r;
}
static ssize_t io_msg0(int fd, void *buf, size_t n, int wr) {
    static int seen[2];
    if (!seen[wr]) { seen[wr] = 1; w64_log("ds4: game's first %s on the pad (%zu bytes)", wr ? "write" : "read", n); }
    if (!wr) {                                        /* newest queued report: older ones are stale */
        ssize_t last = -1, r;
        while ((r = recv(fd, buf, n, MSG_DONTWAIT)) > 0) last = r;
        static unsigned reads; static struct timespec t0;
        if (reads == 0) clock_gettime(CLOCK_MONOTONIC, &t0);
        if (++reads == 2000) {                        /* how often libScePad reads (a DS4 sends every 4 ms) */
            struct timespec t1; clock_gettime(CLOCK_MONOTONIC, &t1);
            double s = (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;
            w64_log("ds4: game read 2000 pad reports in %.1f s (%.1f ms apart)", s, s * 1000.0 / 2000.0);
        }
        if (last > 0) return last;
        if (r == 0) return 0;
    }
    for (;;) {
        ssize_t r = wr ? send(fd, buf, n, MSG_NOSIGNAL) : recv(fd, buf, n, 0);
        if (r < 0 && errno == EINTR) continue;
        return r;
    }
}
static void *io_worker(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_io_lock);
        while (!g_io_head) pthread_cond_wait(&g_io_cv, &g_io_lock);
        IoReq *r = g_io_head; g_io_head = r->next; if (!g_io_head) g_io_tail = NULL;
        pthread_mutex_unlock(&g_io_lock);
        ssize_t n = r->f->stream ? io_msg(r->f->fd, r->buf, r->len, r->write)
                  : r->f->varch && !r->write ? va_read(r->f, r->buf, r->len, (off_t)r->off)
                                 : io_full_nc(r->f->fd, r->buf, r->len, r->write, (off_t)r->off, r->f->nocache);
        DWORD err = 0; ULONG_PTR status = 0;
        if (n < 0) { err = err_from_errno(errno); status = 0xC0000001u; n = 0; }
        else if (!r->write && n == 0 && r->len) { err = ERROR_HANDLE_EOF; status = STATUS_END_OF_FILE; }
        r->ov->InternalHigh = (ULONG_PTR)n;
        __atomic_store_n(&r->ov->Internal, status, __ATOMIC_RELEASE);
        pthread_mutex_lock(&g_k32_lock);
        if (r->ov->hEvent) {
            K32Obj *ev = NULL;
            uintptr_t hv = (uintptr_t)r->ov->hEvent & ~(uintptr_t)1;          /* low bit: "no completion port" flag */
            pthread_mutex_unlock(&g_k32_lock); ev = k32_handle_get((HANDLE)hv); pthread_mutex_lock(&g_k32_lock);
            if (ev && ev->type == OT_EVENT) { ev->signaled = 1; k32_obj_wake(ev); }
        }
        if (r->completion && r->thread) k32_queue_apc(r->thread, r->completion, 3, err, (uint64_t)n, (uint64_t)(uintptr_t)r->ov);
        atomic_fetch_sub(&r->f->io_pending, 1);
        k32_obj_wake(r->f);
        k32_obj_unref(r->f);
        pthread_mutex_unlock(&g_k32_lock);
        free(r);
    }
    return NULL;
}
static void io_submit(K32Obj *f, int write, void *buf, DWORD len, OVERLAPPED *ov, uint64_t completion) {
    if (!g_io_started) {
        pthread_mutex_lock(&g_io_lock);
        if (!g_io_started) { g_io_started = 1; { const char *e = getenv("RT64_IO_WORKERS"); int nw = e ? atoi(e) : 3; if (nw < 1 || nw > 16) nw = 3;   /* 3; 0.1.68 used 6 and was killed for low memory */
              for (int i = 0; i < nw; i++) { pthread_t t; pthread_create(&t, NULL, io_worker, NULL); pthread_detach(t); } } }
        pthread_mutex_unlock(&g_io_lock);
    }
    IoReq *r = calloc(1, sizeof *r);
    r->f = f; r->write = write; r->buf = buf; r->len = len; r->ov = ov; r->completion = completion;
    r->off = (uint64_t)ov->OffsetHigh << 32 | ov->Offset;
    r->thread = completion ? k32_self() : NULL;
    ov->Internal = STATUS_PENDING; ov->InternalHigh = 0;
    pthread_mutex_lock(&g_k32_lock);
    k32_obj_ref(f); atomic_fetch_add(&f->io_pending, 1);
    if (ov->hEvent) {
        K32Obj *ev = NULL; uintptr_t hv = (uintptr_t)ov->hEvent & ~(uintptr_t)1;
        pthread_mutex_unlock(&g_k32_lock); ev = k32_handle_get((HANDLE)hv); pthread_mutex_lock(&g_k32_lock);
        if (ev && ev->type == OT_EVENT) ev->signaled = 0;                     /* Windows resets it when the I/O starts */
    }
    pthread_mutex_unlock(&g_k32_lock);
    pthread_mutex_lock(&g_io_lock);
    if (g_io_tail) g_io_tail->next = r; else g_io_head = r;
    g_io_tail = r;
    pthread_cond_signal(&g_io_cv);
    pthread_mutex_unlock(&g_io_lock);
}
/* The game writes its own log (Documents\\Marvel's Spider-Man Remastered\\*.log): its lines are
 * copied into the runtime log, so the one log.txt shows why the game stops. */
static void game_log_tee(const char *path, const void *buf, size_t n) {
    size_t pl = strlen(path);
    if (pl < 4 || strcasecmp(path + pl - 4, ".log") || !strstr(path, "Documents")) return;
    const char *b = buf, *e = b + n;
    while (b < e) {
        const char *nl = memchr(b, '\n', (size_t)(e - b)); size_t l = (size_t)((nl ? nl : e) - b);
        while (l && (b[l - 1] == '\r')) l--;
        if (l) w64_log("game: %.*s", (int)(l > 400 ? 400 : l), b);
        b = nl ? nl + 1 : e;
    }
}
static BOOL rw(HANDLE h, void *buf, DWORD n, DWORD *done, OVERLAPPED *ov, int write, uint64_t completion) {
    K32Obj *o = file_obj(h);
    if (done) *done = 0;
    if (!o) return FALSE;
    if (o->type == OT_CONSOLE) { if (write) console_out(buf, n); if (done) *done = write ? n : 0; return TRUE; }
    /* The virtual pad (stream) is answered on the caller's thread even when opened overlapped: through
     * the shared I/O workers its reads waited behind the game's asset streaming, the small report queue
     * filled with old reports and new ones were dropped, so short presses never reached the game
     * (0.1.34: menu buttons mostly ignored). ReadFile completing at once is valid for overlapped handles,
     * and libScePad's read/write routines take the TRUE path. */
    if (o->overlapped && ov && !o->stream) { io_submit(o, write, buf, n, ov, completion); K32_ERR(ERROR_IO_PENDING); return completion ? TRUE : FALSE; }
    ssize_t r;
    if (o->stream) r = io_msg(o->fd, buf, n, write);
    else if (ov) {                                    /* synchronous handle, explicit offset */
        off_t off = (off_t)((uint64_t)ov->OffsetHigh << 32 | ov->Offset);
        r = o->varch && !write ? va_read(o, buf, n, off) : io_full_nc(o->fd, buf, n, write, off, o->nocache);
        if (r >= 0) lseek(o->fd, off + r, SEEK_SET);
    } else r = o->varch && !write ? va_read(o, buf, n, -1) : io_full_nc(o->fd, buf, n, write, -1, o->nocache);
    if (r < 0) { K32_ERR(err_from_errno(errno)); return FALSE; }
    if (write && r > 0 && o->host_path) game_log_tee(o->host_path, buf, (size_t)r);
    if (done) *done = (DWORD)r;
    if (ov) {
        ov->Internal = 0; ov->InternalHigh = (ULONG_PTR)r;
        if (ov->hEvent) { K32Obj *ev = k32_handle_get(ov->hEvent); if (ev && ev->type == OT_EVENT) { pthread_mutex_lock(&g_k32_lock); ev->signaled = 1; k32_obj_wake(ev); pthread_mutex_unlock(&g_k32_lock); } }
    }
    return TRUE;
}
BOOL w64_ReadFile(HANDLE h, void *buf, DWORD n, DWORD *rd, OVERLAPPED *ov) { return rw(h, buf, n, rd, ov, 0, 0); }
BOOL w64_WriteFile(HANDLE h, const void *buf, DWORD n, DWORD *wr, OVERLAPPED *ov) { return rw(h, (void *)buf, n, wr, ov, 1, 0); }
BOOL w64_ReadFileEx(HANDLE h, void *buf, DWORD n, OVERLAPPED *ov, uint64_t cr) { K32_ERR(0); return rw(h, buf, n, NULL, ov, 0, cr); }
BOOL w64_WriteFileEx(HANDLE h, const void *buf, DWORD n, OVERLAPPED *ov, uint64_t cr) { K32_ERR(0); return rw(h, (void *)buf, n, NULL, ov, 1, cr); }
static BOOL ov_result(HANDLE h, OVERLAPPED *ov, DWORD *bytes, DWORD ms, BOOL alertable) {
    if (__atomic_load_n(&ov->Internal, __ATOMIC_ACQUIRE) == STATUS_PENDING) {
        if (ms == 0) { K32_ERR(ERROR_IO_INCOMPLETE); return FALSE; }
        K32Obj *w = NULL;
        if (ov->hEvent) w = k32_handle_get((HANDLE)((uintptr_t)ov->hEvent & ~(uintptr_t)1));
        if (!w) w = k32_handle_get(h);
        if (!w) { K32_ERR(ERROR_INVALID_HANDLE); return FALSE; }
        while (__atomic_load_n(&ov->Internal, __ATOMIC_ACQUIRE) == STATUS_PENDING) {
            DWORD r = k32_wait(1, &w, 0, ms, alertable);
            if (r == WAIT_IO_COMPLETION) { K32_ERR(WAIT_IO_COMPLETION); return FALSE; }
            if (r == WAIT_TIMEOUT) { if (__atomic_load_n(&ov->Internal, __ATOMIC_ACQUIRE) != STATUS_PENDING) break; K32_ERR(WAIT_TIMEOUT); return FALSE; }
            if (w->type == OT_EVENT && !w->manual) break;                    /* consumed the auto event: result is in */
        }
    }
    if (bytes) *bytes = (DWORD)ov->InternalHigh;
    ULONG_PTR st = ov->Internal;
    if (st == 0) return TRUE;
    K32_ERR(st == STATUS_END_OF_FILE ? ERROR_HANDLE_EOF : 31u);
    return FALSE;
}
BOOL w64_GetOverlappedResult(HANDLE h, OVERLAPPED *ov, DWORD *bytes, BOOL wait) { return ov_result(h, ov, bytes, wait ? INFINITE : 0, FALSE); }
BOOL w64_GetOverlappedResultEx(HANDLE h, OVERLAPPED *ov, DWORD *bytes, DWORD ms, BOOL alertable) { return ov_result(h, ov, bytes, ms, alertable); }

/* --------------------------------------------------------- file positions */
DWORD w64_SetFilePointer(HANDLE h, LONG lo, LONG *hi, DWORD method) {
    K32Obj *o = file_obj(h); if (!o || o->fd < 0) return 0xFFFFFFFFu;
    int64_t d = hi ? ((int64_t)*hi << 32) | (uint32_t)lo : lo;
    off_t r = o->varch && method == 2 ? lseek(o->fd, (off_t)rt64_lowlod_size(o->varch) + (off_t)d, SEEK_SET)
                                      : lseek(o->fd, (off_t)d, method == 0 ? SEEK_SET : method == 1 ? SEEK_CUR : SEEK_END);
    if (r < 0) { K32_ERR(ERROR_INVALID_PARAMETER - 87 + 131 /* ERROR_NEGATIVE_SEEK */); return 0xFFFFFFFFu; }
    if (hi) *hi = (LONG)((uint64_t)r >> 32);
    K32_ERR(0);
    return (DWORD)r;
}
BOOL w64_SetFilePointerEx(HANDLE h, int64_t d, int64_t *np, DWORD method) {
    K32Obj *o = file_obj(h); if (!o || o->fd < 0) return FALSE;
    off_t r = o->varch && method == 2 ? lseek(o->fd, (off_t)rt64_lowlod_size(o->varch) + (off_t)d, SEEK_SET)
                                      : lseek(o->fd, (off_t)d, method == 0 ? SEEK_SET : method == 1 ? SEEK_CUR : SEEK_END);
    if (r < 0) { K32_ERR(131); return FALSE; }
    if (np) *np = r;
    return TRUE;
}
BOOL w64_SetEndOfFile(HANDLE h) {
    K32Obj *o = file_obj(h); if (!o || o->fd < 0) return FALSE;
    off_t cur = lseek(o->fd, 0, SEEK_CUR);
    if (ftruncate(o->fd, cur)) { K32_ERR(err_from_errno(errno)); return FALSE; }
    return TRUE;
}
BOOL w64_FlushFileBuffers(HANDLE h) { K32Obj *o = file_obj(h); if (!o) return FALSE; if (o->fd >= 0) fdatasync(o->fd); return TRUE; }
DWORD w64_GetFileSize(HANDLE h, DWORD *hi) {
    K32Obj *o = file_obj(h); struct stat st;
    if (!o || o->fd < 0 || ofstat(o, &st)) return 0xFFFFFFFFu;
    if (hi) *hi = (DWORD)((uint64_t)st.st_size >> 32);
    K32_ERR(0);
    return (DWORD)st.st_size;
}
BOOL w64_GetFileSizeEx(HANDLE h, int64_t *sz) {
    K32Obj *o = file_obj(h); struct stat st;
    if (!o || o->fd < 0 || ofstat(o, &st)) return FALSE;
    *sz = st.st_size; return TRUE;
}
DWORD w64_GetFileType(HANDLE h) {
    K32Obj *o = k32_handle_get(h);
    if (!o) { K32_ERR(ERROR_INVALID_HANDLE); return 0; }
    if (o->type == OT_CONSOLE) return 2;                                          /* FILE_TYPE_CHAR */
    struct stat st; if (o->type == OT_FILE && o->fd >= 0 && !ofstat(o, &st) && S_ISFIFO(st.st_mode)) return 3;   /* PIPE */
    return 1;                                                                     /* DISK */
}
static DWORD attrs_of(const struct stat *st, const char *name) {
    DWORD a = S_ISDIR(st->st_mode) ? 0x10 : 0x20;
    if (!(st->st_mode & S_IWUSR)) a |= 1;
    if (name && name[0] == '.' && strcmp(name, ".") && strcmp(name, "..")) a |= 2;  /* FILE_ATTRIBUTE_HIDDEN */
    return a;
}
typedef struct { DWORD attr; DWORD ct[2], at[2], wt[2]; DWORD vol, szhi, szlo, links, idhi, idlo; } BHFI;
BOOL w64_GetFileInformationByHandle(HANDLE h, BHFI *bi) {
    K32Obj *o = file_obj(h); struct stat st;
    if (!o || o->fd < 0 || ofstat(o, &st)) return FALSE;
    memset(bi, 0, sizeof *bi);
    bi->attr = attrs_of(&st, NULL);
    ft_put(bi->ct, k32_filetime_from_unix(st.st_mtim.tv_sec, st.st_mtim.tv_nsec));
    ft_put(bi->at, k32_filetime_from_unix(st.st_atim.tv_sec, st.st_atim.tv_nsec));
    ft_put(bi->wt, k32_filetime_from_unix(st.st_mtim.tv_sec, st.st_mtim.tv_nsec));
    bi->vol = (DWORD)st.st_dev; bi->szhi = (DWORD)((uint64_t)st.st_size >> 32); bi->szlo = (DWORD)st.st_size;
    bi->links = (DWORD)st.st_nlink; bi->idhi = (DWORD)((uint64_t)st.st_ino >> 32); bi->idlo = (DWORD)st.st_ino;
    return TRUE;
}
BOOL w64_GetFileTime(HANDLE h, DWORD *c, DWORD *a, DWORD *w) {
    K32Obj *o = file_obj(h); struct stat st;
    if (!o || o->fd < 0 || ofstat(o, &st)) return FALSE;
    if (c) ft_put(c, k32_filetime_from_unix(st.st_mtim.tv_sec, st.st_mtim.tv_nsec));
    if (a) ft_put(a, k32_filetime_from_unix(st.st_atim.tv_sec, st.st_atim.tv_nsec));
    if (w) ft_put(w, k32_filetime_from_unix(st.st_mtim.tv_sec, st.st_mtim.tv_nsec));
    return TRUE;
}
/* FILE_INFO_BY_HANDLE_CLASS: 0 Basic, 1 Standard, 2 Name, 3 Rename, 4 Disposition, 5 Allocation, 6 EndOfFile, 0x12 Id */
BOOL w64_GetFileInformationByHandleEx(HANDLE h, int cls, void *buf, DWORD size) {
    K32Obj *o = file_obj(h); struct stat st;
    if (!o || o->fd < 0 || ofstat(o, &st)) return FALSE;
    uint8_t *b = buf;
    switch (cls) {
    case 0: if (size < 40) break; memset(b, 0, 40);
        { uint64_t m = k32_filetime_from_unix(st.st_mtim.tv_sec, st.st_mtim.tv_nsec), a = k32_filetime_from_unix(st.st_atim.tv_sec, st.st_atim.tv_nsec);
          memcpy(b, &m, 8); memcpy(b + 8, &a, 8); memcpy(b + 16, &m, 8); memcpy(b + 24, &m, 8); DWORD at = attrs_of(&st, NULL); memcpy(b + 32, &at, 4); }
        return TRUE;
    case 1: if (size < 24) break; memset(b, 0, 24);
        { int64_t alloc = (int64_t)st.st_blocks * 512, eof = st.st_size; DWORD links = (DWORD)st.st_nlink;
          memcpy(b, &alloc, 8); memcpy(b + 8, &eof, 8); memcpy(b + 16, &links, 4); b[20] = (uint8_t)o->delete_on_close; b[21] = S_ISDIR(st.st_mode) ? 1 : 0; }
        return TRUE;
    case 0x12: if (size < 24) break; memset(b, 0, 24);
        { uint64_t vol = (uint64_t)st.st_dev, ino = (uint64_t)st.st_ino; memcpy(b, &vol, 8); memcpy(b + 8, &ino, 8); }
        return TRUE;
    default: w64_log("GetFileInformationByHandleEx: class %d not supported", cls); K32_ERR(50); return FALSE;
    }
    K32_ERR(ERROR_INSUFFICIENT_BUFFER - 122 + 24 /* ERROR_BAD_LENGTH */); return FALSE;
}
BOOL w64_SetFileInformationByHandle(HANDLE h, int cls, void *buf, DWORD size) {
    K32Obj *o = file_obj(h);
    if (!o || o->fd < 0) return FALSE;
    uint8_t *b = buf;
    switch (cls) {
    case 0: return TRUE;                                           /* times/attributes: accepted, not kept */
    case 4: if (size >= 1) o->delete_on_close = b[0] != 0; return TRUE;
    case 5: return TRUE;                                           /* allocation size: a hint */
    case 6: if (size >= 8) { int64_t e; memcpy(&e, b, 8); if (ftruncate(o->fd, (off_t)e)) { K32_ERR(err_from_errno(errno)); return FALSE; } } return TRUE;
    case 3: if (size >= 24) {                                      /* FILE_RENAME_INFO: BOOLEAN replace; HANDLE root; DWORD len; WCHAR name[] */
            DWORD len; memcpy(&len, b + 16, 4);
            WCHAR nm[1024]; DWORD c = len / 2 < 1023 ? len / 2 : 1023; memcpy(nm, b + 20, c * 2); nm[c] = 0;
            char host[2048]; int ex = host_of_w(nm, host, sizeof host);
            if (ex && !b[0]) { K32_ERR(ERROR_ALREADY_EXISTS); return FALSE; }
            if (rename(o->host_path, host)) { K32_ERR(err_from_errno(errno)); return FALSE; }
            forget_parent(o->host_path); forget_parent(host); free(o->host_path); o->host_path = strdup(host);
            return TRUE; }
        break;
    }
    w64_log("SetFileInformationByHandle: class %d not supported", cls); K32_ERR(50); return FALSE;
}

/* --------------------------------------------------- names and attributes */
#define INVALID_FILE_ATTRIBUTES 0xFFFFFFFFu
static DWORD get_attrs(const char *host, int ex) {
    struct stat st;
    if (!ex || stat(host, &st)) { K32_ERR(ERROR_FILE_NOT_FOUND); return INVALID_FILE_ATTRIBUTES; }
    const char *b = strrchr(host, '/');
    return attrs_of(&st, b ? b + 1 : host);
}
DWORD w64_GetFileAttributesW(LPCWSTR n) { char h[2048]; int ex = host_of_w(n, h, sizeof h); return get_attrs(h, ex); }
DWORD w64_GetFileAttributesA(LPCSTR n) { char h[2048]; int ex = host_of_a(n, h, sizeof h); return get_attrs(h, ex); }
typedef struct { DWORD attr; DWORD ct[2], at[2], wt[2]; DWORD szhi, szlo; } WFAD;
BOOL w64_GetFileAttributesExW(LPCWSTR n, int level, WFAD *d) {
    (void)level; char h[2048]; struct stat st;
    if (!host_of_w(n, h, sizeof h) || stat(h, &st)) { K32_ERR(ERROR_FILE_NOT_FOUND); return FALSE; }
    const char *b = strrchr(h, '/');
    d->attr = attrs_of(&st, b ? b + 1 : h);
    ft_put(d->ct, k32_filetime_from_unix(st.st_mtim.tv_sec, st.st_mtim.tv_nsec));
    ft_put(d->at, k32_filetime_from_unix(st.st_atim.tv_sec, st.st_atim.tv_nsec));
    ft_put(d->wt, k32_filetime_from_unix(st.st_mtim.tv_sec, st.st_mtim.tv_nsec));
    d->szhi = S_ISDIR(st.st_mode) ? 0 : (DWORD)((uint64_t)st.st_size >> 32); d->szlo = S_ISDIR(st.st_mode) ? 0 : (DWORD)st.st_size;
    return TRUE;
}
static BOOL set_attrs(const char *h, int ex, DWORD a) {
    if (!ex) { K32_ERR(ERROR_FILE_NOT_FOUND); return FALSE; }
    struct stat st; if (stat(h, &st) == 0 && !S_ISDIR(st.st_mode)) chmod(h, (a & 1) ? (st.st_mode & ~0222) : (st.st_mode | S_IWUSR));
    return TRUE;
}
BOOL w64_SetFileAttributesW(LPCWSTR n, DWORD a) { char h[2048]; int ex = host_of_w(n, h, sizeof h); return set_attrs(h, ex, a); }
BOOL w64_SetFileAttributesA(LPCSTR n, DWORD a) { char h[2048]; int ex = host_of_a(n, h, sizeof h); return set_attrs(h, ex, a); }
static BOOL del_file(const char *h, int ex) {
    if (!ex) { K32_ERR(ERROR_FILE_NOT_FOUND); return FALSE; }
    if (unlink(h)) { K32_ERR(err_from_errno(errno)); return FALSE; }
    forget_parent(h); return TRUE;
}
BOOL w64_DeleteFileW(LPCWSTR n) { char h[2048]; int ex = host_of_w(n, h, sizeof h); return del_file(h, ex); }
BOOL w64_DeleteFileA(LPCSTR n) { char h[2048]; int ex = host_of_a(n, h, sizeof h); return del_file(h, ex); }
BOOL w64_CreateDirectoryW(LPCWSTR n, void *sa) {
    (void)sa; char h[2048];
    if (host_of_w(n, h, sizeof h)) { K32_ERR(ERROR_ALREADY_EXISTS); return FALSE; }
    if (mkdir(h, 0775)) { K32_ERR(errno == ENOENT ? ERROR_PATH_NOT_FOUND : err_from_errno(errno)); return FALSE; }
    forget_parent(h); return TRUE;
}
BOOL w64_RemoveDirectoryW(LPCWSTR n) {
    char h[2048];
    if (!host_of_w(n, h, sizeof h)) { K32_ERR(ERROR_FILE_NOT_FOUND); return FALSE; }
    if (rmdir(h)) { K32_ERR(err_from_errno(errno)); return FALSE; }
    forget_parent(h); return TRUE;
}
static int copy_host(const char *a, const char *b) {
    int in = open(a, O_RDONLY | O_CLOEXEC); if (in < 0) return -1;
    int out = open(b, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0664); if (out < 0) { close(in); return -1; }
    char buf[1 << 16]; ssize_t n; int ok = 0;
    while ((n = read(in, buf, sizeof buf)) > 0) if (write(out, buf, (size_t)n) != n) { ok = -1; break; }
    if (n < 0) ok = -1;
    close(in); if (close(out)) ok = -1;
    return ok;
}
BOOL w64_CopyFileW(LPCWSTR src, LPCWSTR dst, BOOL fail_if_exists) {
    char a[2048], b[2048];
    if (!host_of_w(src, a, sizeof a)) { K32_ERR(ERROR_FILE_NOT_FOUND); return FALSE; }
    int ex = host_of_w(dst, b, sizeof b);
    if (ex && fail_if_exists) { K32_ERR(ERROR_FILE_EXISTS); return FALSE; }
    if (copy_host(a, b)) { K32_ERR(err_from_errno(errno)); return FALSE; }
    forget_parent(b); return TRUE;
}
static BOOL move_host(const char *a, int aex, const char *b, int bex, DWORD flags) {
    if (!aex) { K32_ERR(ERROR_FILE_NOT_FOUND); return FALSE; }
    if (bex && !(flags & 1)) { K32_ERR(ERROR_ALREADY_EXISTS); return FALSE; }       /* MOVEFILE_REPLACE_EXISTING */
    if (rename(a, b)) {
        if (errno != EXDEV || copy_host(a, b) || unlink(a)) { K32_ERR(err_from_errno(errno)); return FALSE; }
    }
    forget_parent(a); forget_parent(b); return TRUE;
}
BOOL w64_MoveFileExW(LPCWSTR s, LPCWSTR d, DWORD flags) {
    char a[2048], b[2048]; int ae = host_of_w(s, a, sizeof a), be = d ? host_of_w(d, b, sizeof b) : 0;
    if (!d) return del_file(a, ae);                                    /* NULL target = delete */
    return move_host(a, ae, b, be, flags);
}
BOOL w64_MoveFileA(LPCSTR s, LPCSTR d) { char a[2048], b[2048]; int ae = host_of_a(s, a, sizeof a), be = host_of_a(d, b, sizeof b); return move_host(a, ae, b, be, 0); }

/* -------------------------------------------------------- current dir etc */
static DWORD put_w(const char *u, LPWSTR buf, DWORD n) {       /* returns chars without NUL, or needed incl NUL */
    WCHAR w[2048]; size_t k = k32_utf8_to_w(u, w, 2048) - 1;
    if (!buf || n <= k) return (DWORD)k + 1;
    memcpy(buf, w, (k + 1) * 2); return (DWORD)k;
}
static DWORD put_a(const char *u, char *buf, DWORD n) {
    size_t k = strlen(u);
    if (!buf || n <= k) return (DWORD)k + 1;
    memcpy(buf, u, k + 1); return (DWORD)k;
}
DWORD w64_GetCurrentDirectoryW(DWORD n, LPWSTR buf) { char c[1024]; pthread_mutex_lock(&g_cwd_lock); snprintf(c, sizeof c, "%s", g_cwd); pthread_mutex_unlock(&g_cwd_lock); return put_w(c, buf, n); }
BOOL w64_SetCurrentDirectoryW(LPCWSTR p) {
    char u[2048], full[2048], h[2048]; struct stat st;
    k32_w_to_utf8(p, u, sizeof u); k32_win_full_path(u, full, sizeof full);
    if (!k32_host_path(full, h, sizeof h) || stat(h, &st) || !S_ISDIR(st.st_mode)) { K32_ERR(ERROR_PATH_NOT_FOUND); return FALSE; }
    size_t l = strlen(full); if (l > 3 && full[l - 1] == '\\') full[l - 1] = 0;
    pthread_mutex_lock(&g_cwd_lock); snprintf(g_cwd, sizeof g_cwd, "%s", full); pthread_mutex_unlock(&g_cwd_lock);
    return TRUE;
}
DWORD w64_GetFullPathNameW(LPCWSTR p, DWORD n, LPWSTR buf, LPWSTR *filepart) {
    char u[2048], full[2048]; k32_w_to_utf8(p, u, sizeof u); k32_win_full_path(u, full, sizeof full);
    size_t pl = strlen(u); if (pl && (u[pl - 1] == '\\' || u[pl - 1] == '/') && strlen(full) > 3) strcat(full, "\\");
    DWORD r = put_w(full, buf, n);
    if (filepart) { *filepart = NULL; if (buf && r < n) { WCHAR *s = buf + r; while (s > buf && s[-1] != '\\') s--; if (*s) *filepart = s; } }
    return r;
}
DWORD w64_GetFullPathNameA(LPCSTR p, DWORD n, char *buf, char **filepart) {
    char u[2048], full[2048]; a_to_utf8(p, u, sizeof u); k32_win_full_path(u, full, sizeof full);
    DWORD r = put_a(full, buf, n);
    if (filepart) { *filepart = NULL; if (buf && r < n) { char *s = strrchr(buf, '\\'); if (s && s[1]) *filepart = s + 1; } }
    return r;
}
DWORD w64_GetTempPathW(DWORD n, LPWSTR buf) { return put_w(WIN_USER "\\AppData\\Local\\Temp\\", buf, n); }
DWORD w64_GetTempPathA(DWORD n, char *buf) { return put_a(WIN_USER "\\AppData\\Local\\Temp\\", buf, n); }
UINT w64_GetTempFileNameA(LPCSTR dir, LPCSTR prefix, UINT unique, char *out) {
    static _Atomic unsigned ctr = 1;
    UINT u = unique ? unique : (UINT)(atomic_fetch_add(&ctr, 1) & 0xFFFF);
    char full[2048];
    for (int tries = 0; tries < 65535; tries++) {
        snprintf(full, sizeof full, "%s%s%.3s%04X.tmp", dir, (dir[0] && dir[strlen(dir) - 1] != '\\') ? "\\" : "", prefix ? prefix : "", u);
        if (unique) break;
        char h[2048];
        if (!host_of_a(full, h, sizeof h)) { int fd = open(h, O_CREAT | O_EXCL | O_WRONLY, 0664); if (fd >= 0) { close(fd); forget_parent(h); break; } }
        u = (u + 1) & 0xFFFF; if (!u) u = 1;
    }
    snprintf(out, 260, "%s", full);
    return u;
}
UINT w64_GetDriveTypeW(LPCWSTR root) { (void)root; return 3; }                       /* DRIVE_FIXED */
UINT w64_GetSystemDirectoryW(LPWSTR buf, UINT n) { return put_w("C:\\Windows\\system32", buf, n); }

/* ------------------------------------------------------------- find files */
typedef struct { char dir[2048]; char mask[512]; char **names; int n, i; } Find;
void k32_find_free(void *p) { Find *f = p; for (int i = 0; i < f->n; i++) free(f->names[i]); free(f->names); free(f); }
typedef struct { DWORD attr; DWORD ct[2], at[2], wt[2]; DWORD szhi, szlo, r0, r1; WCHAR name[260]; WCHAR alt[14]; } WFDW;
/* Windows wildcard match ('*', '?'; "*.*" matches names without a dot too), case-insensitive. */
static int wild(const char *m, const char *s) {
    if (!strcmp(m, "*.*") || !strcmp(m, "*")) return 1;
    for (; *m; m++, s++) {
        if (*m == '*') { m++; if (!*m) return 1; for (; *s; s++) if (wild(m, s)) return 1; return !strcmp(m, ".") || !strcmp(m, ".*"); }
        if (!*s) return (*m == '.' && !m[1]) || (*m == '.' && m[1] == '*' && !m[2]);
        if (*m != '?' && ((unsigned char)*m | 0x20) != ((unsigned char)*s | 0x20) && *m != *s) return 0;
    }
    return !*s;
}
static int find_fill(Find *f, WFDW *d) {
    while (f->i < f->n) {
        const char *nm = f->names[f->i++];
        if (!wild(f->mask, nm)) continue;
        char p[2600]; struct stat st; snprintf(p, sizeof p, "%s/%s", f->dir, nm);
        if (stat(p, &st)) continue;
        memset(d, 0, sizeof *d);
        d->attr = attrs_of(&st, nm);
        ft_put(d->ct, k32_filetime_from_unix(st.st_mtim.tv_sec, st.st_mtim.tv_nsec));
        ft_put(d->at, k32_filetime_from_unix(st.st_atim.tv_sec, st.st_atim.tv_nsec));
        ft_put(d->wt, k32_filetime_from_unix(st.st_mtim.tv_sec, st.st_mtim.tv_nsec));
        if (!S_ISDIR(st.st_mode)) { d->szhi = (DWORD)((uint64_t)st.st_size >> 32); d->szlo = (DWORD)st.st_size; }
        k32_utf8_to_w(nm, d->name, 260);
        return 1;
    }
    return 0;
}
static HANDLE find_first(const char *u, WFDW *d) {
    char full[2048]; k32_win_full_path(u, full, sizeof full);
    char *bs = strrchr(full, '\\');
    char mask[512]; snprintf(mask, sizeof mask, "%s", bs ? bs + 1 : full);
    if (bs) { if (bs == full + 2) bs[1] = 0; else *bs = 0; }
    char host[2048];
    if (!k32_host_path(full, host, sizeof host)) { K32_ERR(ERROR_PATH_NOT_FOUND); return INVALID_HANDLE_VALUE; }
    Find *f = calloc(1, sizeof *f);
    snprintf(f->dir, sizeof f->dir, "%s", host); snprintf(f->mask, sizeof f->mask, "%s", mask);
    DIR *dir = opendir(host);
    if (!dir) { free(f); K32_ERR(ERROR_PATH_NOT_FOUND); return INVALID_HANDLE_VALUE; }
    int cap = 0; struct dirent *e;
    int at_root = strlen(full) <= 3;
    while ((e = readdir(dir))) {
        if (at_root && (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))) continue;
        if (f->n == cap) { cap = cap ? cap * 2 : 32; f->names = realloc(f->names, cap * sizeof *f->names); }
        f->names[f->n++] = strdup(e->d_name);
    }
    closedir(dir);
    if (!find_fill(f, d)) { k32_find_free(f); K32_ERR(ERROR_FILE_NOT_FOUND); return INVALID_HANDLE_VALUE; }
    K32Obj *o = k32_obj_new(OT_FIND); o->find = f;
    return k32_handle_new(o);
}
HANDLE w64_FindFirstFileW(LPCWSTR p, WFDW *d) { char u[2048]; k32_w_to_utf8(p, u, sizeof u); return find_first(u, d); }
HANDLE w64_FindFirstFileExW(LPCWSTR p, int level, WFDW *d, int op, void *filter, DWORD flags) {
    (void)level; (void)filter; (void)flags;
    char u[2048]; k32_w_to_utf8(p, u, sizeof u);
    HANDLE h = find_first(u, d);
    if (h != INVALID_HANDLE_VALUE && op == 1) {                         /* FindExSearchLimitToDirectories: a hint */ }
    return h;
}
BOOL w64_FindNextFileW(HANDLE h, WFDW *d) {
    K32Obj *o = k32_handle_get(h);
    if (!o || o->type != OT_FIND) { K32_ERR(ERROR_INVALID_HANDLE); return FALSE; }
    if (!find_fill(o->find, d)) { K32_ERR(ERROR_NO_MORE_FILES); return FALSE; }
    return TRUE;
}
BOOL w64_FindClose(HANDLE h) { return w64_CloseHandle(h); }

/* ------------------------------------------------------------------ pipes */
BOOL w64_CreatePipe(HANDLE *rd, HANDLE *wr, void *sa, DWORD size) {
    (void)sa; (void)size; int fds[2];
    if (pipe(fds)) { K32_ERR(err_from_errno(errno)); return FALSE; }
    K32Obj *a = k32_obj_new(OT_FILE), *b = k32_obj_new(OT_FILE);
    a->fd = fds[0]; b->fd = fds[1];
    *rd = k32_handle_new(a); *wr = k32_handle_new(b);
    return TRUE;
}

/* ------------------------------------------------------------ shell folders */
/* CSIDL: 0x05 Personal (Documents), 0x1A AppData, 0x1C Local AppData, 0x28 Profile, 0x23 Common AppData */
#define S_OK_ 0
HRESULT w64_SHGetFolderPathW(HWND hwnd, int csidl, HANDLE tok, DWORD flags, LPWSTR out) {
    (void)hwnd; (void)tok; (void)flags;
    const char *p;
    switch (csidl & 0xFF) {
    case 0x05: p = WIN_USER "\\Documents"; break;
    case 0x1A: p = WIN_USER "\\AppData\\Roaming"; break;
    case 0x1C: p = WIN_USER "\\AppData\\Local"; break;
    case 0x28: p = WIN_USER; break;
    case 0x23: p = "C:\\ProgramData"; break;
    case 0x24: p = "C:\\Windows"; break;
    case 0x25: p = "C:\\Windows\\system32"; break;
    default: w64_log("SHGetFolderPathW: CSIDL 0x%x not known, using Documents", csidl); p = WIN_USER "\\Documents"; break;
    }
    char h[2048]; if (!k32_host_path(p, h, sizeof h)) mkdirs(h);
    WCHAR w[1024]; k32_utf8_to_w(p, w, 260); memcpy(out, w, 260 * 2);
    return S_OK_;
}
int w64_SHCreateDirectoryExW(HWND hwnd, LPCWSTR path, void *sa) {
    (void)hwnd; (void)sa; char h[2048];
    if (host_of_w(path, h, sizeof h)) { struct stat st; return stat(h, &st) == 0 && S_ISDIR(st.st_mode) ? (int)ERROR_ALREADY_EXISTS : (int)ERROR_FILE_EXISTS; }
    mkdirs(h); forget_parent(h);
    struct stat st; return stat(h, &st) == 0 ? 0 : (int)ERROR_PATH_NOT_FOUND;
}

const W64Shim w64_k32_file_shims[] = {
#define K(n) W64_SHIM("KERNEL32.dll", n),
    K(GetStdHandle) K(SetStdHandle) K(WriteConsoleA) K(WriteConsoleW) K(GetConsoleMode) K(ReadConsoleW) K(SetConsoleCtrlHandler) K(GetConsoleCP)
    K(CreateFileW) K(CreateFileA) K(ReadFile) K(WriteFile) K(ReadFileEx) K(WriteFileEx)
    K(GetOverlappedResult) K(GetOverlappedResultEx)
    K(SetFilePointer) K(SetFilePointerEx) K(SetEndOfFile) K(FlushFileBuffers) K(GetFileSize) K(GetFileSizeEx) K(GetFileType)
    K(GetFileInformationByHandle) K(GetFileTime) K(GetFileInformationByHandleEx) K(SetFileInformationByHandle)
    K(GetFileAttributesW) K(GetFileAttributesA) K(GetFileAttributesExW) K(SetFileAttributesW) K(SetFileAttributesA)
    K(DeleteFileW) K(DeleteFileA) K(CreateDirectoryW) K(RemoveDirectoryW) K(CopyFileW) K(MoveFileExW) K(MoveFileA)
    K(GetCurrentDirectoryW) K(SetCurrentDirectoryW) K(GetFullPathNameW) K(GetFullPathNameA)
    K(GetTempPathW) K(GetTempPathA) K(GetTempFileNameA) K(GetDriveTypeW) K(GetSystemDirectoryW)
    K(FindFirstFileW) K(FindFirstFileExW) K(FindNextFileW) K(FindClose) K(CreatePipe)
#undef K
    W64_SHIM("SHELL32.dll", SHGetFolderPathW), W64_SHIM("SHELL32.dll", SHCreateDirectoryExW),
    { NULL, NULL, NULL }
};
