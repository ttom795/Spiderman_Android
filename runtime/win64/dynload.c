/* LoadLibrary / GetProcAddress policy for the modules the exe loads at run
 * time (strings in the exe; see IMPORTS.md "Runtime-loaded"). A module either
 * resolves to a runtime implementation (REAL), or LoadLibrary fails with
 * ERROR_MOD_NOT_FOUND so the game takes its fallback (ABSENT).
 *
 * The one that matters most: d3d12.dll is vkd3d-proton (D3D12 on Vulkan). The game's renderer is
 * D3D12-only; its D3D11 driver is framework scaffolding that cannot draw the game. */
#include "win64_shim.h"
#include <strings.h>

typedef enum { MOD_REAL, MOD_ABSENT } ModPolicy;
typedef struct { const char *name; ModPolicy pol; const char *why; } ModRule;

static const ModRule MODS[] = {
    /* rendering: D3D11 through dxvk-native */
    {"d3d11.dll",            MOD_REAL,   "D3D11CreateDevice -> dxvk"},
    {"dxgi.dll",             MOD_REAL,   "CreateDXGIFactory/1/2 -> dxvk dxgi; 'Failed to load dxgi.dll' is fatal"},
    {"D3DCompiler_47.dll",   MOD_REAL,   "REQUIRED by the D3D11 driver (NxD3D11Driver loads it with d3d11.dll and fails without it); D3DCompile builds the vs_4_0/ps_4_0 Quad* shaders"},
    {"d3d12.dll",            MOD_REAL,   "D3D12 on Vulkan: vkd3d-proton (stub_d3d12.c, d3d12_bridge.c)"},
    {"dstorage.dll",         MOD_ABSENT, "DirectStorage off (EnableDirectStorage); plain file reads"},
    /* input / audio / system */
    {"XInput1_4.dll",        MOD_REAL,   "XInputGetState/SetState/GetCapabilities -> runtime/input.c"},
    {"XInput1_3.dll",        MOD_REAL,   "same"},
    {"XInput9_1_0.dll",      MOD_REAL,   "same"},
    {"XAudio2_9.dll",        MOD_REAL,   "XAudio2Create (Wwise output); FAudio is a candidate implementation"},
    {"XAudio2_8.dll",        MOD_ABSENT, "only tried if 2_9 is missing"},
    {"XAudio2_7.dll",        MOD_ABSENT, "COM-registered fallback; CoCreateInstance on its CLSID fails"},
    {"version.dll",          MOD_REAL,   "GetFileVersionInfoSizeW/GetFileVersionInfoW/VerQueryValueW: OS version check, report 10.0.19045"},
    {"ntdll.dll",            MOD_REAL,   "RtlCaptureStackBackTrace and friends (same model as the kernel32 Rtl* imports)"},
    {"api-ms-win-core-synch-l1-2-0.dll", MOD_REAL, "UCRT: WaitOnAddress family if asked; else it falls back to kernel32"},
    {"kernel32.dll",         MOD_REAL,   "UCRT try_get_function names (list in IMPORTS.md)"},
    /* off */
    {"api-ms-win-core-winrt-l1-1-0.dll", MOD_ABSENT, "RoInitialize/WindowsCreateStringReference: no WinRT"},
    {"nvapi64.dll",          MOD_ABSENT, "'Failed to load NVAPI' (no 3D Vision, HDR, Surround)"},
    {"atiadlxx.dll",         MOD_ABSENT, "ADL off"},
    {"atiadlxy.dll",         MOD_ABSENT, "ADL off"},
    {"atidxx64.dll",         MOD_ABSENT, "AMD driver probe"},
    {"nvldumd.dll",          MOD_ABSENT, "NVIDIA driver probe"}, {"nvldumdx.dll", MOD_ABSENT, "NVIDIA driver probe"},
    {"nvpowerapi.dll",       MOD_ABSENT, ""},
    {"nvngx_dlss.dll",       MOD_ABSENT, "DLSS off"}, {"_nvngx.dll", MOD_ABSENT, ""}, {"nvngx.dll", MOD_ABSENT, ""},
    {"sl.interposer.dll",    MOD_REAL,   "delay-imported on the D3D12 path: Streamline features fail (stub_vendor.c), D3D12SerializeRootSignature is vkd3d-proton's"},
    {"ssl.dlss_g.dll",       MOD_ABSENT, ""},
    {"libxess.dll",          MOD_ABSENT, "'Disabling XeSS as it is not supported'"},
    {"amd_fidelityfx_dx12.dll", MOD_ABSENT, "'Disabling FSR as it is not supported'"},
    {"bink2w64.dll",         MOD_REAL,   "delay-imported: the recompiled DLL from the game folder (gen64/bink, loader.c); stub_bink.c if it fails to load"},
    {"hkCompatFormats.dll",  MOD_ABSENT, "Havok legacy asset formats; only for old data, the game goes on without it"},
    {"gattaca.dll",          MOD_ABSENT, "Wwise effect plug-in (SeismixFX); Wwise logs the missing plug-in and goes on"},
    {"wintrust.dll",         MOD_ABSENT, "WinVerifyTrust for Streamline signature check"},
    {"crypt32.dll",          MOD_ABSENT, "certificate checks for the same"},
    {"Setupapi.dll",         MOD_REAL,   "same stubs as the static import (stub_vendor.c)"},
    {"dbghelp.dll",          MOD_REAL,   "same stubs as the static import"},
    {"mscoree.dll",          MOD_ABSENT, "CRT exit path probe"},
    {"wldp.dll",             MOD_ABSENT, ""}, {"devobj.dll", MOD_ABSENT, ""}, {"drvstore.dll", MOD_ABSENT, ""},
    {"cryptbase.dll",        MOD_ABSENT, ""}, {"cryptnet.dll", MOD_ABSENT, ""}, {"msasn1.dll", MOD_ABSENT, ""},
};

/* Returns 1 and the rule for a module name (any directory part ignored),
 * 0 when the name is unknown: the runtime should then fail the load and log
 * it, so new modules show up in the first log. */
int w64_module_rule(const char *path, int *is_real, const char **why) {
    const char *base = path;
    for (const char *p = path; *p; p++) if (*p == '\\' || *p == '/') base = p + 1;
    for (unsigned i = 0; i < sizeof MODS / sizeof MODS[0]; i++)
        if (!strcasecmp(base, MODS[i].name)) { *is_real = MODS[i].pol == MOD_REAL; *why = MODS[i].why; return 1; }
    return 0;
}

/* Names the statically linked UCRT asks GetProcAddress(kernel32/api-ms-*) for.
 * Each either maps to the runtime's kernel32 shim of the same name, or returns
 * NULL, after which the UCRT uses its down-level path. NULL is fine for all but
 * the ones marked REQUIRED (no down-level path in the UCRT). */
const char *const w64_ucrt_dynamic_names[] = {
    "AppPolicyGetProcessTerminationMethod", /* NULL ok */
    "AreFileApisANSI", "CompareStringEx", "EnumSystemLocalesEx", "FlsAlloc" /* REQUIRED-ish: else TLS fallback */,
    "GetActiveWindow", "GetDateFormatEx", "GetEnabledXStateFeatures", "GetFileInformationByHandleEx",
    "GetLastActivePopup", "GetLocaleInfoEx", "GetSystemTimePreciseAsFileTime", "GetTimeFormatEx",
    "GetUserDefaultLocaleName", "GetUserObjectInformationW", "GetXStateFeaturesMask", "InitializeCriticalSectionEx",
    "IsValidLocaleName", "LCIDToLocaleName", "LCMapStringEx", "LocaleNameToLCID", "LocateXStateFeature",
    "MessageBoxW", "RoInitialize", "RoUninitialize", "SetThreadStackGuarantee", "SystemFunction036" /* RtlGenRandom: REQUIRED for rand_s */,
    "InitializeConditionVariable", "WakeAllConditionVariable", "SleepConditionVariableCS", "CreateEventExW",
    "CreateSemaphoreExW", "CreateThreadpoolTimer", "SetThreadpoolTimer", "WaitForThreadpoolTimerCallbacks",
    "CloseThreadpoolTimer", "CreateThreadpoolWait", "SetThreadpoolWait", "CloseThreadpoolWait",
    "FlushProcessWriteBuffers", "FreeLibraryWhenCallbackReturns", "GetCurrentProcessorNumber",
    "CreateSymbolicLinkW", "GetTickCount64", "SetFileInformationByHandle", "InitOnceExecuteOnce",
    NULL
};
