/* LoadLibrary / GetModuleHandle / GetProcAddress / GetModuleFileName.
 *
 * The exe is the only real image. Every other module is either implemented by
 * the runtime (a fake module handle whose exports are the registered shims) or
 * absent (LoadLibrary fails with ERROR_MOD_NOT_FOUND so the game takes its
 * fallback), as runtime/win64/dynload.c decides. A fake handle points at a
 * small MZ/PE header, because some code checks the module's headers. */
#include "core_int.h"
#include <ctype.h>

#define ERROR_MOD_NOT_FOUND_ 126u
#define ERROR_PROC_NOT_FOUND 127u
#define ERROR_INSUFFICIENT_BUFFER 122u

int w64_module_rule(const char *path, int *is_real, const char **why) __attribute__((weak));

typedef struct { char name[64]; uint8_t *hdr; int refs; } Mod;
static Mod g_mods[128]; static int g_nmods;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

/* modules that are part of every Windows process: always "loaded" */
static const char *const SYSTEM[] = { "kernel32", "kernelbase", "ntdll", "user32", "gdi32", "advapi32", "shell32",
    "ole32", "oleaut32", "uxtheme", "ws2_32", "winmm", "bcrypt", "hid", "setupapi", "dbghelp", "iphlpapi",
    "winhttp", "pdh", "mfplat", "mfreadwrite", "faultrep", "version", "ucrtbase", "msvcrt", NULL };

static void base_name(const char *path, char *out, size_t n) {
    const char *s = path; const char *p;
    if ((p = strrchr(s, '\\'))) s = p + 1;
    if ((p = strrchr(s, '/'))) s = p + 1;
    size_t k = 0; for (; *s && k + 1 < n; s++) out[k++] = (char)tolower((unsigned char)*s);
    out[k] = 0;
    if (k > 4 && !strcmp(out + k - 4, ".dll")) out[k - 4] = 0;
}
static uint8_t *fake_header(void) {
    uint8_t *h = rt64_mmap(0x10000);              /* 64 KB aligned like a real module base (mmap is page aligned; good enough) */
    h[0] = 'M'; h[1] = 'Z'; *(uint32_t *)(h + 0x3C) = 0x80;
    memcpy(h + 0x80, "PE\0\0", 4); *(uint16_t *)(h + 0x84) = 0x8664; *(uint16_t *)(h + 0x94) = 0xF0;
    *(uint16_t *)(h + 0x98) = 0x20B;               /* PE32+ */
    return h;
}
static uint64_t mod_handle(const char *bn, int load) {
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_nmods; i++) if (!strcmp(g_mods[i].name, bn)) { if (load) g_mods[i].refs++; pthread_mutex_unlock(&g_lock); return (uint64_t)(uintptr_t)g_mods[i].hdr; }
    uint64_t h = 0;
    if (g_nmods < 128) {
        Mod *m = &g_mods[g_nmods++]; snprintf(m->name, sizeof m->name, "%s", bn); m->hdr = fake_header(); m->refs = 1;
        h = (uint64_t)(uintptr_t)m->hdr;
    }
    pthread_mutex_unlock(&g_lock);
    return h;
}
const char *rt64_module_name(uint64_t h) {
    if (h == rt64_image.base || !h) return "spider-man";
    { const RtGuestDll *g = rt64_guest_dll_of(h); if (g && g->base == h) return g->name; }
    for (int i = 0; i < g_nmods; i++) if ((uint64_t)(uintptr_t)g_mods[i].hdr == h) return g_mods[i].name;
    return NULL;
}
static int is_self(const char *bn) { return !strcmp(bn, "spider-man") || !strcmp(bn, "spider-man.exe"); }
static int is_system(const char *bn) { for (int i = 0; SYSTEM[i]; i++) if (!strcmp(SYSTEM[i], bn)) return 1; return 0; }

/* Recompiled DLLs (gen64/<name>/, linked in when generated): loaded from the game folder.
 * Without its table, or if loading fails, the module falls back to the runtime's stand-in. */
extern const RtFunc bink_funcs[] __attribute__((weak));
extern const size_t bink_nfuncs __attribute__((weak));
static const struct { const char *name, *file; const RtFunc *funcs; const size_t *n; const char *off_env; } GUEST[] = {
    { "bink2w64", "bink2w64.dll", bink_funcs, &bink_nfuncs, "RT64_NO_BINK" },
};
static uint64_t guest_load(const char *bn) {
    for (size_t i = 0; i < sizeof GUEST / sizeof *GUEST; i++) {
        if (strcmp(bn, GUEST[i].name)) continue;
        const RtGuestDll *g = rt64_guest_dll_named(bn);
        if (g) return g->base;
        static int tried[sizeof GUEST / sizeof *GUEST];
        if (tried[i] || !GUEST[i].funcs || !GUEST[i].n || !*GUEST[i].n || getenv(GUEST[i].off_env)) return 0;
        tried[i] = 1;
        char path[1100]; snprintf(path, sizeof path, "%s/%s", rt64_game_dir, GUEST[i].file);
        g = rt64_load_guest_dll(path, bn, GUEST[i].funcs, *GUEST[i].n);
        if (!g) return 0;
        if (g->entry) {
            uint64_t a[3] = { g->base, 1 /* DLL_PROCESS_ATTACH */, 0 };
            uint64_t ok = rt64_call_guest(g->entry, 3, a);
            rt64_log("%s: DllMain(PROCESS_ATTACH) -> %llu", GUEST[i].file, (unsigned long long)(uint32_t)ok);
            if (!(uint32_t)ok) return 0;
        }
        return g->base;
    }
    return 0;
}

static uint64_t load(const char *path, int load_it) {
    char bn[96]; base_name(path, bn, sizeof bn);
    if (is_self(bn)) return rt64_image.base;
    uint64_t gb = guest_load(bn);
    if (gb) return gb;
    int real = 0; const char *why = "";
    int known = w64_module_rule ? w64_module_rule(path, &real, &why) : 0;
    if (known && !real) {
        rt64_log("LoadLibrary(%s): absent by design (%s)", path, why);
        w64_set_last_error(ERROR_MOD_NOT_FOUND_); return 0;
    }
    if (!known && !is_system(bn) && strncmp(bn, "api-ms-win-", 11) && strncmp(bn, "ext-ms-win-", 11)) {
        rt64_log("LoadLibrary(%s): unknown module, failing it", path);
        w64_set_last_error(ERROR_MOD_NOT_FOUND_); return 0;
    }
    (void)load_it;
    return mod_handle(bn, 1);
}
uint64_t rt64_load_library(const char *p) { return load(p, 1); }
uint64_t rt64_module_export(uint64_t h, const char *name) {
    const RtGuestDll *g = rt64_guest_dll_of(h);
    return g ? rt64_guest_dll_export(g, name) : 0;
}
static HMODULE k_LoadLibraryA(LPCSTR p) { return p ? (HMODULE)(uintptr_t)load(p, 1) : NULL; }
static HMODULE k_LoadLibraryW(LPCWSTR w) { char p[512]; rt64_w2a(w, p, sizeof p); return w ? (HMODULE)(uintptr_t)load(p, 1) : NULL; }
static HMODULE k_LoadLibraryExA(LPCSTR p, HANDLE f, DWORD fl) { (void)f; (void)fl; return k_LoadLibraryA(p); }
static HMODULE k_LoadLibraryExW(LPCWSTR p, HANDLE f, DWORD fl) { (void)f; (void)fl; return k_LoadLibraryW(p); }
static BOOL k_FreeLibrary(HMODULE h) { (void)h; return TRUE; }
static uint64_t get_handle(const char *p) {
    if (!p) return rt64_image.base;
    char bn[96]; base_name(p, bn, sizeof bn);
    if (is_self(bn)) return rt64_image.base;
    { const RtGuestDll *g = rt64_guest_dll_named(bn); if (g) return g->base; }
    for (int i = 0; i < g_nmods; i++) if (!strcmp(g_mods[i].name, bn)) return (uint64_t)(uintptr_t)g_mods[i].hdr;
    if (is_system(bn) || !strncmp(bn, "api-ms-win-", 11)) return mod_handle(bn, 0);
    w64_set_last_error(ERROR_MOD_NOT_FOUND_); return 0;
}
static HMODULE k_GetModuleHandleA(LPCSTR p) { return (HMODULE)(uintptr_t)get_handle(p); }
static HMODULE k_GetModuleHandleW(LPCWSTR w) { if (!w) return (HMODULE)(uintptr_t)rt64_image.base; char p[512]; rt64_w2a(w, p, sizeof p); return (HMODULE)(uintptr_t)get_handle(p); }
#define GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS 4u
static BOOL k_GetModuleHandleExW(DWORD fl, LPCWSTR w, HMODULE *out) {
    if (!out) return FALSE;
    if (fl & GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS) {
        uint64_t a = (uint64_t)(uintptr_t)w;
        const RtGuestDll *g = rt64_guest_dll_of(a);
        *out = rt64_in_image(a) ? (HMODULE)(uintptr_t)rt64_image.base : g ? (HMODULE)(uintptr_t)g->base : NULL;
        return *out != NULL;
    }
    *out = k_GetModuleHandleW(w); return *out != NULL;
}
static BOOL k_GetModuleHandleExA(DWORD fl, LPCSTR p, HMODULE *out) {
    if (fl & GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS) return k_GetModuleHandleExW(fl, (LPCWSTR)p, out);
    if (!out) return FALSE; *out = k_GetModuleHandleA(p); return *out != NULL;
}
extern const char *rt64_ordinal_name(const char *dll, unsigned ord);   /* loader.c */
uint64_t rt64_bink_trace(const char *name, uint64_t real) __attribute__((weak));   /* stub_bink_imports.c */
static uint64_t k_GetProcAddress(HMODULE h, LPCSTR name) {
    const RtGuestDll *gd = rt64_guest_dll_of((uint64_t)(uintptr_t)h);
    if (gd && gd->base == (uint64_t)(uintptr_t)h) {                  /* a recompiled DLL: its own exports */
        uint64_t r = rt64_guest_dll_export(gd, name);
        if (r && !strcmp(gd->name, "bink2w64") && rt64_bink_trace) r = rt64_bink_trace(name, r);
        if (!r) { if ((uintptr_t)name < 0x10000) rt64_log("GetProcAddress(%s, #%u): no such export", gd->name, (unsigned)(uintptr_t)name);
                  else rt64_log("GetProcAddress(%s, %s): no such export", gd->name, name);
                  w64_set_last_error(ERROR_PROC_NOT_FOUND); }
        return r;
    }
    const char *mod = rt64_module_name((uint64_t)(uintptr_t)h);
    if ((uintptr_t)name < 0x10000) {                     /* by ordinal: only the fixed ws2_32 numbers are known */
        const char *on = mod ? rt64_ordinal_name(mod, (unsigned)(uintptr_t)name) : NULL;
        if (!on) { rt64_log("GetProcAddress by ordinal #%u (%s): not supported", (unsigned)(uintptr_t)name, mod ? mod : "?");
                   w64_set_last_error(ERROR_PROC_NOT_FOUND); return 0; }
        name = on;
    }
    if (!mod) { w64_set_last_error(6); return 0; }
    uint64_t r = 0;
    if (!strcmp(mod, "spider-man")) {
        /* the exe's own exports (rare): not needed so far */
        rt64_log("GetProcAddress(exe, %s): exe exports not supported", name);
    } else {
        r = rt64_proc_address(mod, name);
        if (!r && (!strcmp(mod, "kernel32") || !strcmp(mod, "kernelbase") || !strncmp(mod, "api-ms-win-", 11))) r = rt64_proc_address_any(name);
    }
    if (!r) { rt64_log("GetProcAddress(%s, %s): not implemented, returning NULL", mod, name); w64_set_last_error(ERROR_PROC_NOT_FOUND); }
    return r;
}
static DWORD file_name(HMODULE h, char *out) {
    const char *mod = rt64_module_name((uint64_t)(uintptr_t)h);
    if (!mod) return 0;
    if (!strcmp(mod, "spider-man")) strcpy(out, RT64_GUEST_EXE_PATH);
    else if (rt64_guest_dll_named(mod)) snprintf(out, 300, "%s\\%s.dll", RT64_GUEST_GAME_DIR, mod);
    else snprintf(out, 300, "C:\\Windows\\System32\\%s.dll", mod);
    return (DWORD)strlen(out);
}
static DWORD k_GetModuleFileNameW(HMODULE h, WCHAR *buf, DWORD n) {
    char p[320]; DWORD len = file_name(h, p);
    if (!len) { w64_set_last_error(126); return 0; }
    if (!n) return 0;
    WCHAR w[320]; size_t k = rt64_a2w(p, w, 320);
    if (k >= n) { memcpy(buf, w, (n - 1) * 2); buf[n - 1] = 0; w64_set_last_error(ERROR_INSUFFICIENT_BUFFER); return n; }
    memcpy(buf, w, (k + 1) * 2); return (DWORD)k;
}
static DWORD k_GetModuleFileNameA(HMODULE h, char *buf, DWORD n) {
    char p[320]; DWORD len = file_name(h, p);
    if (!len) { w64_set_last_error(126); return 0; }
    if (!n) return 0;
    if (len >= n) { memcpy(buf, p, n - 1); buf[n - 1] = 0; w64_set_last_error(ERROR_INSUFFICIENT_BUFFER); return n; }
    memcpy(buf, p, len + 1); return len;
}
static BOOL k_DisableThreadLibraryCalls(HMODULE h) { (void)h; return TRUE; }

/* psapi (K32*): the game asks about its own process. Only the exe is reported:
 * the system DLLs it imports are emulated and have no image to describe. */
static BOOL k_K32EnumProcessModules(HANDLE proc, HMODULE *mods, DWORD cb, DWORD *needed) {
    (void)proc;
    if (needed) *needed = sizeof(HMODULE);
    if (mods && cb >= sizeof(HMODULE)) mods[0] = (HMODULE)(uintptr_t)rt64_image.base;
    return TRUE;
}
static DWORD k_K32GetModuleBaseNameA(HANDLE proc, HMODULE h, char *buf, DWORD n) {
    (void)proc;
    char p[320]; DWORD len = file_name(h ? h : (HMODULE)(uintptr_t)rt64_image.base, p);
    if (!len || !n) { w64_set_last_error(len ? ERROR_INSUFFICIENT_BUFFER : 126); return 0; }
    const char *b = strrchr(p, '\\'); b = b ? b + 1 : p;
    size_t bl = strlen(b); if (bl >= n) bl = n - 1;
    memcpy(buf, b, bl); buf[bl] = 0; return (DWORD)bl;
}
static DWORD k_K32GetModuleFileNameExA(HANDLE proc, HMODULE h, char *buf, DWORD n) {
    (void)proc; return k_GetModuleFileNameA(h ? h : (HMODULE)(uintptr_t)rt64_image.base, buf, n);
}
typedef struct { void *base; DWORD size; void *entry; } MODULEINFO64;
static BOOL k_K32GetModuleInformation(HANDLE proc, HMODULE h, MODULEINFO64 *mi, DWORD cb) {
    (void)proc;
    if (!mi || cb < sizeof *mi) { w64_set_last_error(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    if (h && (uint64_t)(uintptr_t)h != rt64_image.base) { w64_set_last_error(126); return FALSE; }
    mi->base = (void *)(uintptr_t)rt64_image.base; mi->size = (DWORD)rt64_image.size;
    mi->entry = (void *)(uintptr_t)rt64_image.entry;
    return TRUE;
}

const W64Shim rt64_module_shims[] = {
#define S(n) { "KERNEL32.dll", #n, (W64Fn)k_##n }
    S(LoadLibraryA), S(LoadLibraryW), S(LoadLibraryExA), S(LoadLibraryExW), S(FreeLibrary),
    S(GetModuleHandleA), S(GetModuleHandleW), S(GetModuleHandleExA), S(GetModuleHandleExW), S(GetProcAddress),
    S(GetModuleFileNameA), S(GetModuleFileNameW), S(DisableThreadLibraryCalls),
    S(K32EnumProcessModules), S(K32GetModuleBaseNameA), S(K32GetModuleFileNameExA), S(K32GetModuleInformation),
#undef S
    { NULL, NULL, NULL }
};
