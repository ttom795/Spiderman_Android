#include "win64_shim.h"
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
typedef void *HKEY;
void vreg_init(const char *);
LONG w64_RegOpenKeyExA(HKEY, LPCSTR, DWORD, DWORD, HKEY *);
LONG w64_RegOpenKeyExW(HKEY, LPCWSTR, DWORD, DWORD, HKEY *);
LONG w64_RegCreateKeyExA(HKEY, LPCSTR, DWORD, char *, DWORD, DWORD, void *, HKEY *, DWORD *);
LONG w64_RegQueryValueExA(HKEY, LPCSTR, DWORD *, DWORD *, uint8_t *, DWORD *);
LONG w64_RegQueryValueExW(HKEY, LPCWSTR, DWORD *, DWORD *, uint8_t *, DWORD *);
LONG w64_RegSetValueExA(HKEY, LPCSTR, DWORD, DWORD, const uint8_t *, DWORD);
LONG w64_RegGetValueA(HKEY, LPCSTR, LPCSTR, DWORD, DWORD *, uint8_t *, DWORD *);
LONG w64_RegCloseKey(HKEY);
void w64_set_last_error(DWORD e) { (void)e; }
void w64_log(const char *f, ...) { va_list a; va_start(a, f); vprintf(f, a); va_end(a); putchar('\n'); }
#define HKCU ((HKEY)(uintptr_t)0x80000001u)
#define HKLM ((HKEY)(uintptr_t)0x80000002u)
static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)
int main(int argc, char **argv) {
    setenv("LB_RENDER_SIZE", "960x432", 1);
    vreg_init(argv[1]);
    HKEY k; DWORD t, d, cb, disp;
    /* the game's reads */
    CHECK(w64_RegOpenKeyExA(HKCU, "Software\\Insomniac Games\\Marvel's Spider-Man Remastered", 0, 0x20019, &k) == 0);
    cb = 4; CHECK(w64_RegQueryValueExA(k, "TextureQuality", NULL, &t, (uint8_t *)&d, &cb) == 0 && t == 4 && d == 0);
    cb = 4; CHECK(w64_RegQueryValueExA(k, "FullscreenWidth", NULL, &t, (uint8_t *)&d, &cb) == 0 && d == 960);
    cb = 4; CHECK(w64_RegQueryValueExA(k, "RTReflections", NULL, &t, (uint8_t *)&d, &cb) == 0 && d == 0);
    cb = 4; CHECK(w64_RegQueryValueExA(k, "Sharpness", NULL, &t, (uint8_t *)&d, &cb) == 2);   /* not set: game default */
    /* the game writes a corrected value (in-game change) */
    d = 1; CHECK(w64_RegSetValueExA(k, "ShadowQuality", 0, 4, (uint8_t *)&d, 4) == 0);
    w64_RegCloseKey(k);
    /* create path, as the game does on first run */
    CHECK(w64_RegCreateKeyExA(HKCU, "Software\\Insomniac Games\\Marvel's Spider-Man Remastered", 0, NULL, 0, 0xF003F, NULL, &k, &disp) == 0 && disp == 2);
    w64_RegCloseKey(k);
    /* Windows version, wide API */
    uint16_t sub[80]; const char *s = "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion"; int i = 0; for (; s[i]; i++) sub[i] = s[i]; sub[i] = 0;
    uint16_t nm[] = {'C','u','r','r','e','n','t','B','u','i','l','d',0};
    CHECK(w64_RegOpenKeyExW(HKLM, sub, 0, 0, &k) == 0);
    uint16_t buf[32]; cb = sizeof buf; CHECK(w64_RegQueryValueExW(k, nm, NULL, &t, (uint8_t *)buf, &cb) == 0 && t == 1 && buf[0] == '1' && buf[4] == '5' && buf[5] == 0);
    cb = 2; CHECK(w64_RegQueryValueExW(k, nm, NULL, &t, (uint8_t *)buf, &cb) == 234 && cb == 12);   /* ERROR_MORE_DATA + size */
    w64_RegCloseKey(k);
    cb = 4; CHECK(w64_RegGetValueA(HKLM, "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", "CurrentMajorVersionNumber", 0x10, &t, (uint8_t *)&d, &cb) == 0 && d == 10);
    char a[16]; cb = sizeof a; CHECK(w64_RegGetValueA(HKLM, "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", "CurrentBuild", 0x02, &t, (uint8_t *)a, &cb) == 0 && !strcmp(a, "19045"));
    CHECK(w64_RegOpenKeyExA(HKCU, "Software\\Nope", 0, 0, &k) == 2);
    printf(fails ? "%d FAILED\n" : "all checks passed\n", fails);
    return fails != 0;
}
