/* Windows helper (MinGW, run under Wine): loads the user's d3dcompiler_47.dll
 * and compiles the game's six start-up shaders with exactly the arguments the
 * game uses (no name, defines or include, flags 0/0), writing <entry>.dxbc.
 * usage: d3dc_bake.exe d3dcompiler_47.dll quad.hlsl outdir */
#include <windows.h>
#include <stdio.h>
typedef struct ID3DBlobVtbl {
    HRESULT (WINAPI *QueryInterface)(void *, const GUID *, void **);
    ULONG (WINAPI *AddRef)(void *); ULONG (WINAPI *Release)(void *);
    LPVOID (WINAPI *GetBufferPointer)(void *); SIZE_T (WINAPI *GetBufferSize)(void *);
} ID3DBlobVtbl;
typedef struct { ID3DBlobVtbl *v; } ID3DBlob;
typedef HRESULT (WINAPI *D3DCompile_t)(LPCVOID, SIZE_T, LPCSTR, const void *, void *, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob **, ID3DBlob **);
int main(int argc, char **argv) {
    if (argc < 4) return 2;
    HMODULE m = LoadLibraryA(argv[1]);
    if (!m) { printf("LoadLibrary failed %lu\n", GetLastError()); return 1; }
    D3DCompile_t comp = (D3DCompile_t)GetProcAddress(m, "D3DCompile");
    FILE *f = fopen(argv[2], "rb"); static char src[65536]; size_t n = fread(src, 1, sizeof src, f); fclose(f);
    static const char *E[6][2] = { {"QuadVertexShader","vs_4_0"}, {"QuadPixelShaderColor","ps_4_0"}, {"QuadPixelShaderBorder","ps_4_0"},
                                   {"QuadPixelShaderTexture","ps_4_0"}, {"QuadPixelShaderGamma","ps_4_0"}, {"QuadPixelShaderGammaHDR","ps_4_0"} };
    int bad = 0;
    for (int i = 0; i < 6; i++) {
        ID3DBlob *code = NULL, *err = NULL;
        HRESULT hr = comp(src, n, NULL, NULL, NULL, E[i][0], E[i][1], 0, 0, &code, &err);
        if (err) { printf("%s messages: %s\n", E[i][0], (char *)err->v->GetBufferPointer(err)); }
        if (hr < 0 || !code) { printf("%s: FAILED hr=0x%08lx\n", E[i][0], (unsigned long)hr); bad++; continue; }
        char p[600]; snprintf(p, sizeof p, "%s/%s.dxbc", argv[3], E[i][0]);
        FILE *o = fopen(p, "wb"); fwrite(code->v->GetBufferPointer(code), 1, code->v->GetBufferSize(code), o); fclose(o);
        printf("%s %s: %u bytes\n", E[i][0], E[i][1], (unsigned)code->v->GetBufferSize(code));
    }
    return bad;
}
