/* Host test for d3dcompile.c: the exe's own HLSL bytes, the game's exact
 * arguments. usage: d3dcompile_test quad.hlsl blobdir */
#include "win64_shim.h"
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
HRESULT w64_D3DCompile(const void *, size_t, const char *, const void *, void *, const char *, const char *, uint32_t, uint32_t, void **, void **);
void w64_set_last_error(DWORD e) { (void)e; }
void w64_log(const char *f, ...) { va_list a; va_start(a, f); vprintf(f, a); va_end(a); putchar('\n'); }
typedef struct { void *qi; uint32_t (*AddRef)(void *); uint32_t (*Release)(void *); void *(*Ptr)(void *); size_t (*Size)(void *); } Vt;
static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)
static size_t rd(const char *p, uint8_t *buf, size_t cap) { FILE *f = fopen(p, "rb"); if (!f) return 0; size_t n = fread(buf, 1, cap, f); fclose(f); return n; }
int main(int argc, char **argv) {
    static uint8_t src[65536], ref[8192]; size_t n = rd(argv[1], src, sizeof src);
    static const char *E[6][2] = { {"QuadVertexShader","vs_4_0"}, {"QuadPixelShaderColor","ps_4_0"}, {"QuadPixelShaderBorder","ps_4_0"},
                                   {"QuadPixelShaderTexture","ps_4_0"}, {"QuadPixelShaderGamma","ps_4_0"}, {"QuadPixelShaderGammaHDR","ps_4_0"} };
    for (int i = 0; i < 6; i++) {
        void *code = (void *)1, *err = (void *)1;
        HRESULT hr = w64_D3DCompile(src, n, NULL, NULL, NULL, E[i][0], E[i][1], 0, 0, &code, &err);
        CHECK(hr == 0 && code && !err);
        if (!code) continue;
        Vt *vt = *(Vt **)code; char p[512]; snprintf(p, sizeof p, "%s/%s.dxbc", argv[2], E[i][0]);
        size_t rn = rd(p, ref, sizeof ref);
        CHECK(vt->Size(code) == rn && !memcmp(vt->Ptr(code), ref, rn));
        CHECK(vt->AddRef(code) == 2 && vt->Release(code) == 1 && vt->Release(code) == 0);
    }
    void *code, *err;
    CHECK(w64_D3DCompile(src, n, NULL, NULL, NULL, "QuadPixelShaderNope", "ps_4_0", 0, 0, &code, &err) < 0 && !code && err);
    if (err) { Vt *vt = *(Vt **)err; printf("error blob: %.80s...\n", (char *)vt->Ptr(err)); vt->Release(err); }
    src[10] ^= 1;
    CHECK(w64_D3DCompile(src, n, NULL, NULL, NULL, "QuadVertexShader", "vs_4_0", 0, 0, &code, NULL) < 0 && !code);
    src[10] ^= 1;
    CHECK(w64_D3DCompile(src, n, NULL, NULL, NULL, "QuadVertexShader", "vs_4_0", 1, 0, &code, NULL) < 0);
    printf(fails ? "%d FAILED\n" : "all checks passed\n", fails);
    return fails != 0;
}
