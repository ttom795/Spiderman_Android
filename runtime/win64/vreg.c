/* Virtual registry for the 64-bit Spider-Man runtime.
 *
 * The game keeps its settings in HKCU\Software\Insomniac Games\Marvel's
 * Spider-Man Remastered (one REG_DWORD per setting; decimal settings are
 * stored x1000, see NxSettings at 0x141cfb360) and checks the Windows version
 * under HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion. This file serves
 * both from memory and keeps them in <save>/registry.reg, in the regedit
 * export format, so the file can be read and hand-edited, and a .reg exported
 * from a PC (<save>/settings.reg) is imported once on the next start.
 *
 * Seeding (vreg_init):
 *   - SEED values are written only when missing: the game's quality settings,
 *     all at their lowest for low-end phones. The game may change them later
 *     (in-game menu) and those changes are kept.
 *   - FORCED values are rewritten on every start: the render size
 *     (port_settings.c), and features this port can't provide (ray tracing, upscalers,
 *     frame generation, HDR, Reflex, exclusive fullscreen).
 *   - The Windows version reads 10.0.19045 everywhere (it must agree with
 *     GetVersionExW and version.dll, see IMPORTS.md).
 * The quality levels' numbers come from the game's data files, not the exe;
 * 0 is assumed to be the lowest. Every read of the game's key is logged with
 * the value returned, and every write, so the first run shows what the game
 * really uses (it writes its own corrected values back).
 *
 * Guest pointers are host pointers (win64_shim.h): the API functions below
 * take and fill real pointers. Thread safe (one lock). */
#include "win64_shim.h"
#include <stdio.h>
#include <stdlib.h>
#include <strings.h>
#include <ctype.h>
#include <pthread.h>

typedef void *HKEY;
#define HKEY_CLASSES_ROOT  ((HKEY)(uintptr_t)0x80000000u)
#define HKEY_CURRENT_USER  ((HKEY)(uintptr_t)0x80000001u)
#define HKEY_LOCAL_MACHINE ((HKEY)(uintptr_t)0x80000002u)
#define HKEY_USERS         ((HKEY)(uintptr_t)0x80000003u)
#define REG_NONE      0u
#define REG_SZ        1u
#define REG_EXPAND_SZ 2u
#define REG_BINARY    3u
#define REG_DWORD     4u
#define REG_MULTI_SZ  7u
#define REG_QWORD     11u
#define ERROR_FILE_NOT_FOUND    2u
#define ERROR_INVALID_HANDLE    6u
#define ERROR_INVALID_PARAMETER 87u
#define ERROR_MORE_DATA         234u
#define ERROR_UNSUPPORTED_TYPE  1630u
#define REG_CREATED_NEW_KEY     1u
#define REG_OPENED_EXISTING_KEY 2u
/* RegGetValue flags */
#define RRF_RT_REG_NONE   0x01u
#define RRF_RT_REG_SZ     0x02u
#define RRF_RT_REG_EXPAND_SZ 0x04u
#define RRF_RT_REG_BINARY 0x08u
#define RRF_RT_REG_DWORD  0x10u
#define RRF_RT_REG_MULTI_SZ 0x20u
#define RRF_RT_REG_QWORD  0x40u
#define RRF_NOEXPAND      0x10000000u
#define RRF_ZEROONFAILURE 0x20000000u

#define GAME_KEY "HKEY_CURRENT_USER\\Software\\Insomniac Games\\Marvel's Spider-Man Remastered"
#define GFX_KEY GAME_KEY "\\Graphics"   /* where the game keeps its display and graphics settings */
#define VER_KEY  "HKEY_LOCAL_MACHINE\\SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion"
#define CPU_KEY  "HKEY_LOCAL_MACHINE\\HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0"

/* ------------------------------------------------------------------ store */
typedef struct { char *name; DWORD type; uint8_t *data; DWORD size; } Val;
typedef struct Key { char *path; Val *v; int nv, cap; } Key;   /* path: full, root spelled out */
static Key *g_keys; static int g_nkeys, g_capkeys;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_file[1100];
static int g_dirty_suspend;            /* while loading: don't save on every set */

static char *dupstr(const char *s) { size_t n = strlen(s) + 1; char *d = malloc(n); memcpy(d, s, n); return d; }
static Key *key_find(const char *path) {
    for (int i = 0; i < g_nkeys; i++) if (!strcasecmp(g_keys[i].path, path)) return &g_keys[i];
    return NULL;
}
static Key *key_get(const char *path, int create, int *created) {
    Key *k = key_find(path);
    if (created) *created = 0;
    if (k || !create) return k;
    /* make the parents too, so a later open of a parent succeeds */
    char tmp[1024]; snprintf(tmp, sizeof tmp, "%s", path);
    char *bs = strrchr(tmp, '\\');
    if (bs && strchr(tmp, '\\') != bs) { *bs = 0; key_get(tmp, 1, NULL); }
    if (g_nkeys == g_capkeys) { g_capkeys = g_capkeys ? g_capkeys * 2 : 16; g_keys = realloc(g_keys, g_capkeys * sizeof *g_keys); }
    k = &g_keys[g_nkeys++]; memset(k, 0, sizeof *k); k->path = dupstr(path);
    if (created) *created = 1;
    return k;
}
static Val *val_find(Key *k, const char *name) {
    for (int i = 0; i < k->nv; i++) if (!strcasecmp(k->v[i].name, name)) return &k->v[i];
    return NULL;
}
static void val_set(Key *k, const char *name, DWORD type, const void *data, DWORD size) {
    Val *v = val_find(k, name);
    if (!v) {
        if (k->nv == k->cap) { k->cap = k->cap ? k->cap * 2 : 8; k->v = realloc(k->v, k->cap * sizeof *k->v); }
        v = &k->v[k->nv++]; memset(v, 0, sizeof *v); v->name = dupstr(name);
    }
    free(v->data);
    v->type = type; v->size = size; v->data = malloc(size ? size : 1);
    if (size) memcpy(v->data, data, size);
}
static void set_dword(const char *path, const char *name, DWORD d) { val_set(key_get(path, 1, NULL), name, REG_DWORD, &d, 4); }
static void set_sz(const char *path, const char *name, const char *s) {
    /* REG_SZ data is stored UTF-16LE with its terminator, as Windows keeps it */
    size_t n = strlen(s) + 1; uint16_t *w = malloc(n * 2);
    for (size_t i = 0; i < n; i++) w[i] = (unsigned char)s[i];
    val_set(key_get(path, 1, NULL), name, REG_SZ, w, (DWORD)(n * 2)); free(w);
}
static int has_val(const char *path, const char *name) { Key *k = key_find(path); return k && val_find(k, name); }

/* ------------------------------------------------------------ .reg files */
static void save_locked(void) {
    if (!g_file[0] || g_dirty_suspend) return;
    char tmp[1200]; snprintf(tmp, sizeof tmp, "%s.tmp", g_file);
    FILE *f = fopen(tmp, "w"); if (!f) return;
    fprintf(f, "Windows Registry Editor Version 5.00\n");
    for (int i = 0; i < g_nkeys; i++) {
        Key *k = &g_keys[i];
        fprintf(f, "\n[%s]\n", k->path);
        for (int j = 0; j < k->nv; j++) {
            Val *v = &k->v[j];
            fputc('"', f); for (const char *p = v->name; *p; p++) { if (*p == '"' || *p == '\\') fputc('\\', f); fputc(*p, f); } fputs("\"=", f);
            if (v->type == REG_DWORD && v->size == 4) { DWORD d; memcpy(&d, v->data, 4); fprintf(f, "dword:%08x\n", d); }
            else if (v->type == REG_SZ && !(v->size & 1)) {
                fputc('"', f);
                for (DWORD c = 0; c + 1 < v->size / 2; c++) {
                    uint16_t ch; memcpy(&ch, v->data + c * 2, 2);
                    if (!ch) break;
                    if (ch == '"' || ch == '\\') fputc('\\', f);
                    if (ch < 0x80) fputc(ch, f);                      /* UTF-8 for the rest */
                    else if (ch < 0x800) { fputc(0xC0 | ch >> 6, f); fputc(0x80 | (ch & 63), f); }
                    else { fputc(0xE0 | ch >> 12, f); fputc(0x80 | (ch >> 6 & 63), f); fputc(0x80 | (ch & 63), f); }
                }
                fputs("\"\n", f);
            } else {
                if (v->type == REG_BINARY) fputs("hex:", f); else fprintf(f, "hex(%x):", v->type);
                for (DWORD b = 0; b < v->size; b++) fprintf(f, "%s%02x", b ? "," : "", v->data[b]);
                fputc('\n', f);
            }
        }
    }
    if (fclose(f) == 0) rename(tmp, g_file); else remove(tmp);
}

/* Read a .reg file (regedit writes UTF-16LE with a BOM; ours is UTF-8). */
static char *read_reg_text(const char *path) {
    FILE *f = fopen(path, "rb"); if (!f) return NULL;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    if (n <= 0 || n > (8 << 20)) { fclose(f); return NULL; }
    unsigned char *b = malloc(n + 2); size_t got = fread(b, 1, n, f); fclose(f); b[got] = b[got + 1] = 0;
    if (got >= 2 && b[0] == 0xFF && b[1] == 0xFE) {           /* UTF-16LE -> UTF-8 */
        char *o = malloc(got * 2 + 1); size_t k = 0;
        for (size_t i = 2; i + 1 < got; i += 2) {
            unsigned c = b[i] | b[i + 1] << 8;
            if (c < 0x80) o[k++] = (char)c;
            else if (c < 0x800) { o[k++] = (char)(0xC0 | c >> 6); o[k++] = (char)(0x80 | (c & 63)); }
            else { o[k++] = (char)(0xE0 | c >> 12); o[k++] = (char)(0x80 | (c >> 6 & 63)); o[k++] = (char)(0x80 | (c & 63)); }
        }
        o[k] = 0; free(b); return o;
    }
    if (got >= 3 && b[0] == 0xEF && b[1] == 0xBB && b[2] == 0xBF) memmove(b, b + 3, got - 2);
    return (char *)b;
}
static int utf8_to_u16(const char *s, uint16_t *out, int cap) {
    int n = 0; const unsigned char *p = (const unsigned char *)s;
    while (*p && n < cap - 1) {
        unsigned c = *p++;
        if (c >= 0xE0 && p[0] && p[1]) { c = (c & 15) << 12 | (p[0] & 63) << 6 | (p[1] & 63); p += 2; }
        else if (c >= 0xC0 && p[0]) { c = (c & 31) << 6 | (p[0] & 63); p += 1; }
        out[n++] = (uint16_t)c;
    }
    out[n++] = 0; return n;
}
/* Parse regedit text. Returns the number of values read. */
static int parse_reg(char *t) {
    Key *k = NULL; int nvals = 0;
    char *line = t;
    while (line && *line) {
        char *next = strchr(line, '\n'); if (next) *next++ = 0;
        /* join continuation lines ending in '\' (long hex values) */
        size_t L = strlen(line); while (L && (line[L - 1] == '\r' || line[L - 1] == ' ')) line[--L] = 0;
        while (L && line[L - 1] == '\\' && next) {
            line[--L] = 0;
            char *nn = strchr(next, '\n'); if (nn) *nn++ = 0;
            char *cont = next; while (*cont == ' ' || *cont == '\t') cont++;
            size_t cl = strlen(cont); while (cl && (cont[cl - 1] == '\r' || cont[cl - 1] == ' ')) cont[--cl] = 0;
            memmove(line + L, cont, cl + 1); L += cl; next = nn;
        }
        if (line[0] == '[') {
            char *e = strrchr(line, ']');
            if (e) { *e = 0; k = line[1] == '-' ? NULL : key_get(line + 1, 1, NULL); }
        } else if (k && (line[0] == '"' || line[0] == '@')) {
            char name[512]; int n = 0; char *p = line;
            if (*p == '@') { p++; }
            else { p++; while (*p && *p != '"' && n < 511) { if (*p == '\\' && p[1]) p++; name[n++] = *p++; } if (*p == '"') p++; }
            name[n] = 0;
            if (*p != '=') goto next_line;
            p++;
            if (*p == '"') {                                   /* string */
                char s[4096]; int m = 0; p++;
                while (*p && *p != '"' && m < 4095) { if (*p == '\\' && p[1]) p++; s[m++] = *p++; }
                s[m] = 0;
                uint16_t w[4096]; int wn = utf8_to_u16(s, w, 4096);
                val_set(k, name, REG_SZ, w, (DWORD)(wn * 2)); nvals++;
            } else if (!strncasecmp(p, "dword:", 6)) {
                DWORD d = (DWORD)strtoul(p + 6, NULL, 16); val_set(k, name, REG_DWORD, &d, 4); nvals++;
            } else if (!strncasecmp(p, "hex", 3)) {
                DWORD type = REG_BINARY; p += 3;
                if (*p == '(') { type = (DWORD)strtoul(p + 1, &p, 16); if (*p == ')') p++; }
                if (*p == ':') p++;
                uint8_t buf[8192]; DWORD sz = 0;
                while (*p && sz < sizeof buf) { while (*p == ',' || *p == ' ') p++; if (!isxdigit((unsigned char)*p)) break; buf[sz++] = (uint8_t)strtoul(p, &p, 16); }
                val_set(k, name, type, buf, sz); nvals++;
            } else if (line[1] == '=' && p[0] == '-') { /* "name"=- : delete (not needed; ignored) */ }
        }
    next_line:
        line = next;
    }
    return nvals;
}

/* ---------------------------------------------------------------- seeding */
static void seed(void) {
    /* Windows 10 22H2 */
    if (!has_val(VER_KEY, "CurrentMajorVersionNumber")) set_dword(VER_KEY, "CurrentMajorVersionNumber", 10);
    if (!has_val(VER_KEY, "CurrentMinorVersionNumber")) set_dword(VER_KEY, "CurrentMinorVersionNumber", 0);
    set_sz(VER_KEY, "CurrentBuild", "19045");
    set_sz(VER_KEY, "CurrentBuildNumber", "19045");
    set_sz(VER_KEY, "CurrentVersion", "6.3");
    set_sz(VER_KEY, "DisplayVersion", "22H2");
    set_sz(VER_KEY, "ProductName", "Windows 10 Pro");
    set_dword(VER_KEY, "UBR", 3803);
    if (!has_val(CPU_KEY, "ProcessorNameString")) set_sz(CPU_KEY, "ProcessorNameString", "ARM64 (Spider-Man Recompiled)");
    if (!has_val(CPU_KEY, "~MHz")) set_dword(CPU_KEY, "~MHz", 2000);

    /* The game's settings, lowest first (written only when missing). */
    static const char *const SEED0[] = {
        "TextureQuality", "TextureFiltering", "ShadowQuality", "DOFQuality", "AmbientOcclusionQuality",
        "LevelOfDetail", "VehicleDetail", "CrowdDetail", "HairQuality", "ScreenSpaceReflections", "AA",
        "ParticleLighting", "RTReflectionResolution", "RTGeometryDetail",
        "Bloom", "Vignette", "ChromaticAberration", "LensFlares", "DynamicResolutionTargetFPS",
        "MotionBlurScale", "FilmGrainStrength", "MultiMonitorEnabled", "ForcedAspectRatio",
        "ForceHalfRefreshRate", "Monitor", "WindowLeft", "WindowTop", "Vignette", "AsyncCompute", "UpscaleMethod",
    };
    for (unsigned i = 0; i < sizeof SEED0 / sizeof *SEED0; i++)
        if (!has_val(GFX_KEY, SEED0[i])) set_dword(GFX_KEY, SEED0[i], 0);
    /* FirstRun != 0 (or missing) makes the game write its own High defaults over every setting;
     * it sets 0 itself after a first run. Kept at 0 so the low settings above are what it reads. */
    set_dword(GAME_KEY, "FirstRun", 0);
    if (!has_val(GFX_KEY, "Fullscreen")) set_dword(GFX_KEY, "Fullscreen", 1);
    if (!has_val(GFX_KEY, "WindowMaximized")) set_dword(GFX_KEY, "WindowMaximized", 1);
    if (!has_val(GFX_KEY, "RefreshRate")) set_dword(GFX_KEY, "RefreshRate", 60);

    /* Forced on every start: the render size, and what the port can't do. */
    int w = 1066, h = 480;
    const char *rs = getenv("LB_RENDER_SIZE");                 /* "WxH", port_settings.c */
    if (rs) { int a, b; if (sscanf(rs, "%dx%d", &a, &b) == 2 && a > 0 && b > 0) { w = a; h = b; } }
    /* The game runs fullscreen at FullscreenWidth x FullscreenHeight (the render size).
     * The windowed sizes are unused but validated against limits of their own, so they stay at a
     * size that always passes. */
    set_dword(GFX_KEY, "FullscreenWidth", (DWORD)w); set_dword(GFX_KEY, "FullscreenHeight", (DWORD)h);
    static const char *const WIN_W[] = { "WindowWidth", "UserWindowWidth" };
    static const char *const WIN_H[] = { "WindowHeight", "UserWindowHeight" };
    { int ww = 1280, wh = 720; const char *ws = getenv("RT64_WINDOW_SIZE"); int a, b;
      if (ws && sscanf(ws, "%dx%d", &a, &b) == 2 && a > 0 && b > 0) { ww = a; wh = b; }
      for (int i = 0; i < 2; i++) { set_dword(GFX_KEY, WIN_W[i], (DWORD)ww); set_dword(GFX_KEY, WIN_H[i], (DWORD)wh); } }
    static const char *const OFF[] = {
        "ExclusiveFullscreen", "VSync",                                   /* dxvk paces frames (frame cap) */
        "RTReflections", "UpscaleMethod", "FrameGen", "DLSSG", "ReflexMode", "HDR", "AsyncCompute",
    };
    for (unsigned i = 0; i < sizeof OFF / sizeof *OFF; i++) set_dword(GFX_KEY, OFF[i], 0);
    /* Upscale quality (Ultra Performance 0 ... Ultra Quality Plus 5) only matters with an upscaler;
     * UpscaleMethod is forced to None above, so this is inert (the small picture was the swapchain
     * scaling mode, fixed in d3d12_bridge.c). */
    set_dword(GFX_KEY, "UpscaleQuality", 5);
    /* Controllers: libScePad (the game's default, "EnableLibScePad" = 1) finds a DualShock 4 over
     * SetupAPI/HID; ds4.c presents the phone's controller as one, so the game shows PlayStation
     * prompts (always; RT64_DS4=0 is a developer override back to XInput, xinput.c).
     * Windows.Gaming.Input needs WinRT: off. */
    { const char *e = getenv("RT64_DS4"); set_dword(GAME_KEY "\\Input", "EnableLibScePad", (e && *e == '0') ? 0 : 1); }
    set_dword(GAME_KEY "\\Input", "EnableWindowsGamingInput", 0);
}

void vreg_init(const char *save_dir) {
    pthread_mutex_lock(&g_lock);
    snprintf(g_file, sizeof g_file, "%s/registry.reg", save_dir);
    g_dirty_suspend = 1;
    char *t = read_reg_text(g_file);
    int nv = t ? parse_reg(t) : 0; free(t);
    w64_log("registry: %d values from %s", nv, g_file);
    /* a regedit export from a PC, imported once (then renamed) */
    char imp[1200]; snprintf(imp, sizeof imp, "%s/settings.reg", save_dir);
    if ((t = read_reg_text(imp))) {
        int ni = parse_reg(t); free(t);
        char done[1300]; snprintf(done, sizeof done, "%s.imported", imp); rename(imp, done);
        w64_log("registry: imported %d values from settings.reg (renamed to settings.reg.imported)", ni);
    }
    seed();
    g_dirty_suspend = 0;
    save_locked();
    pthread_mutex_unlock(&g_lock);
}

/* ----------------------------------------------------------------- handles */
typedef struct { uint32_t magic; char path[1024]; } Hnd;
#define HMAGIC 0x52454731u
static const char *root_name(HKEY h) {
    switch ((uint32_t)(uintptr_t)h) {
    case 0x80000000u: return "HKEY_CLASSES_ROOT";
    case 0x80000001u: return "HKEY_CURRENT_USER";
    case 0x80000002u: return "HKEY_LOCAL_MACHINE";
    case 0x80000003u: return "HKEY_USERS";
    }
    return NULL;
}
/* full path of (parent, sub); 0 when the parent is not a key */
static int full_path(HKEY parent, const char *sub, char *out, size_t n) {
    const char *base = root_name(parent);
    if (!base) { Hnd *p = (Hnd *)parent; if (!p || p->magic != HMAGIC) return 0; base = p->path; }
    if (!sub || !*sub) snprintf(out, n, "%s", base);
    else { while (*sub == '\\') sub++; snprintf(out, n, "%s\\%s", base, sub); }
    size_t l = strlen(out); while (l && out[l - 1] == '\\') out[--l] = 0;
    return 1;
}
static HKEY new_handle(const char *path) {
    Hnd *h = malloc(sizeof *h); h->magic = HMAGIC; snprintf(h->path, sizeof h->path, "%s", path); return (HKEY)h;
}
static void w2a(const WCHAR *w, char *out, size_t n) {          /* UTF-16 -> UTF-8 (names and paths) */
    size_t k = 0;
    if (!w) { out[0] = 0; return; }
    for (; *w && k + 4 < n; w++) {
        unsigned c = *w;
        if (c < 0x80) out[k++] = (char)c;
        else if (c < 0x800) { out[k++] = (char)(0xC0 | c >> 6); out[k++] = (char)(0x80 | (c & 63)); }
        else { out[k++] = (char)(0xE0 | c >> 12); out[k++] = (char)(0x80 | (c >> 6 & 63)); out[k++] = (char)(0x80 | (c & 63)); }
    }
    out[k] = 0;
}
static int is_game_key(const char *path) { return !strncasecmp(path, GAME_KEY, sizeof GAME_KEY - 1); }   /* and its subkeys */

/* ---------------------------------------------------------- API (A and W) */
static LONG open_key(HKEY parent, const char *sub, HKEY *out, int create, DWORD *disp) {
    char path[1024];
    if (!out) return ERROR_INVALID_PARAMETER;
    if (!full_path(parent, sub, path, sizeof path)) return ERROR_INVALID_HANDLE;
    pthread_mutex_lock(&g_lock);
    int created = 0;
    Key *k = key_get(path, create, &created);
    if (created) save_locked();
    pthread_mutex_unlock(&g_lock);
    if (!k) { *out = NULL; return ERROR_FILE_NOT_FOUND; }
    if (disp) *disp = created ? REG_CREATED_NEW_KEY : REG_OPENED_EXISTING_KEY;
    *out = new_handle(path);
    return ERROR_SUCCESS;
}
LONG w64_RegOpenKeyExA(HKEY h, LPCSTR sub, DWORD opt, DWORD sam, HKEY *out) {
    (void)opt; (void)sam; return open_key(h, sub, out, 0, NULL);
}
LONG w64_RegOpenKeyExW(HKEY h, LPCWSTR sub, DWORD opt, DWORD sam, HKEY *out) {
    char s[1024]; w2a(sub, s, sizeof s); (void)opt; (void)sam; return open_key(h, s, out, 0, NULL);
}
LONG w64_RegCreateKeyExA(HKEY h, LPCSTR sub, DWORD res, char *cls, DWORD opt, DWORD sam, void *sa, HKEY *out, DWORD *disp) {
    (void)res; (void)cls; (void)opt; (void)sam; (void)sa; return open_key(h, sub, out, 1, disp);
}
LONG w64_RegCloseKey(HKEY h) {
    if (root_name(h)) return ERROR_SUCCESS;
    Hnd *p = (Hnd *)h; if (!p || p->magic != HMAGIC) return ERROR_INVALID_HANDLE;
    p->magic = 0; free(p); return ERROR_SUCCESS;
}

/* Copy a value out. wide: REG_SZ data as UTF-16 (W API) or converted to ANSI (A API). */
static LONG query(HKEY h, const char *name, DWORD *type, uint8_t *data, DWORD *cb, int wide) {
    char path[1024];
    if (!full_path(h, NULL, path, sizeof path)) return ERROR_INVALID_HANDLE;
    pthread_mutex_lock(&g_lock);
    Key *k = key_find(path); Val *v = k ? val_find(k, name ? name : "") : NULL;
    LONG r = ERROR_SUCCESS;
    if (!v) {
        r = ERROR_FILE_NOT_FOUND;
        if (is_game_key(path)) w64_log("registry: game read %s: not set", name);
    } else {
        uint8_t tmp[8192]; const uint8_t *src = v->data; DWORD size = v->size;
        int is_str = v->type == REG_SZ || v->type == REG_EXPAND_SZ || v->type == REG_MULTI_SZ;
        if (is_str && !wide) {                                  /* UTF-16 -> ANSI (Latin-1 range) */
            DWORD n = v->size / 2; if (n > sizeof tmp) n = sizeof tmp;
            for (DWORD i = 0; i < n; i++) { uint16_t c; memcpy(&c, v->data + i * 2, 2); tmp[i] = c < 256 ? (uint8_t)c : '?'; }
            src = tmp; size = n;
        }
        if (type) *type = v->type;
        if (data) {
            if (!cb) r = ERROR_INVALID_PARAMETER;
            else if (*cb < size) r = ERROR_MORE_DATA;
            else memcpy(data, src, size);
        }
        if (cb) *cb = size;
        if (is_game_key(path) && v->type == REG_DWORD) { DWORD d; memcpy(&d, v->data, 4); w64_log("registry: game read %s = %u", name, d); }
    }
    pthread_mutex_unlock(&g_lock);
    return r;
}
LONG w64_RegQueryValueExA(HKEY h, LPCSTR name, DWORD *res, DWORD *type, uint8_t *data, DWORD *cb) {
    (void)res; return query(h, name, type, data, cb, 0);
}
LONG w64_RegQueryValueExW(HKEY h, LPCWSTR name, DWORD *res, DWORD *type, uint8_t *data, DWORD *cb) {
    char n[512]; w2a(name, n, sizeof n); (void)res; return query(h, n, type, data, cb, 1);
}
LONG w64_RegSetValueExA(HKEY h, LPCSTR name, DWORD res, DWORD type, const uint8_t *data, DWORD cb) {
    char path[1024]; (void)res;
    if (!full_path(h, NULL, path, sizeof path)) return ERROR_INVALID_HANDLE;
    pthread_mutex_lock(&g_lock);
    Key *k = key_get(path, 1, NULL);
    if (type == REG_SZ || type == REG_EXPAND_SZ || type == REG_MULTI_SZ) {   /* keep strings as UTF-16 */
        uint16_t *w = malloc((cb + 1) * 2); DWORD n = 0;
        for (DWORD i = 0; i < cb; i++) w[n++] = data[i];
        if (!n || w[n - 1]) w[n++] = 0;
        val_set(k, name ? name : "", type, w, n * 2); free(w);
    } else val_set(k, name ? name : "", type, data, cb);
    if (is_game_key(path) && type == REG_DWORD && cb == 4) { DWORD d; memcpy(&d, data, 4); w64_log("registry: game wrote %s = %u", name, d); }
    save_locked();
    pthread_mutex_unlock(&g_lock);
    return ERROR_SUCCESS;
}
LONG w64_RegGetValueA(HKEY h, LPCSTR sub, LPCSTR name, DWORD flags, DWORD *type, uint8_t *data, DWORD *cb) {
    HKEY k = h; LONG r;
    if (sub && *sub) { if ((r = w64_RegOpenKeyExA(h, sub, 0, 0, &k)) != ERROR_SUCCESS) goto fail; }
    DWORD t = 0, size = cb ? *cb : 0;
    r = query(k, name, &t, data, cb, 0);
    if (r == ERROR_SUCCESS) {
        DWORD want = 0;
        switch (t) { case REG_SZ: want = RRF_RT_REG_SZ; break; case REG_EXPAND_SZ: want = RRF_RT_REG_EXPAND_SZ; break;
                     case REG_DWORD: want = RRF_RT_REG_DWORD; break; case REG_QWORD: want = RRF_RT_REG_QWORD; break;
                     case REG_BINARY: want = RRF_RT_REG_BINARY; break; case REG_MULTI_SZ: want = RRF_RT_REG_MULTI_SZ; break;
                     default: want = RRF_RT_REG_NONE; }
        if (!(flags & want & 0xFFFF)) r = ERROR_UNSUPPORTED_TYPE;
        else if (type) *type = t;
    }
    (void)size;
    if (k != h) w64_RegCloseKey(k);
fail:
    if (r != ERROR_SUCCESS && (flags & RRF_ZEROONFAILURE) && data && cb) memset(data, 0, *cb);
    return r;
}

const W64Shim w64_vreg_shims[] = {
    W64_SHIM("ADVAPI32.dll", RegOpenKeyExA),   W64_SHIM("ADVAPI32.dll", RegOpenKeyExW),
    W64_SHIM("ADVAPI32.dll", RegCreateKeyExA), W64_SHIM("ADVAPI32.dll", RegCloseKey),
    W64_SHIM("ADVAPI32.dll", RegQueryValueExA), W64_SHIM("ADVAPI32.dll", RegQueryValueExW),
    W64_SHIM("ADVAPI32.dll", RegSetValueExA),  W64_SHIM("ADVAPI32.dll", RegGetValueA),
    { NULL, NULL, NULL }
};
