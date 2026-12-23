/* Vendor and optional-feature libraries, all switched off so the game takes
 * its own fallback path. Each return value is the one the exe tests for; the
 * log line the game prints in that case is quoted. See IMPORTS.md. */
#include "win64_shim.h"

/* ---- amd_ags_x64.dll: AMD GPU Services. Failure -> "AGS init failed with
 * code %d" and the D3D11 device comes from plain D3D11CreateDevice. */
#define AGS_SUCCESS 0
#define AGS_FAILURE 1
static int w64_agsInitialize(int ver, const void *cfg, void **ctx, void *gpuInfo) {
    (void)ver; (void)cfg; (void)gpuInfo; W64_ONCE("agsInitialize -> AGS_FAILURE");
    if (ctx) *ctx = NULL;
    return AGS_FAILURE;
}
static int w64_agsDeInitialize(void *ctx) { (void)ctx; return AGS_SUCCESS; }
static int w64_agsDriverExtensionsDX11_CreateDevice(void *ctx, const void *a, const void *b, void *c) {
    (void)ctx; (void)a; (void)b; (void)c; return AGS_FAILURE; }
static int w64_agsDriverExtensionsDX11_SetDiskShaderCacheEnabled(void *ctx, int on) { (void)ctx; (void)on; return AGS_FAILURE; }
static int w64_agsDriverExtensionsDX11_SetMaxAsyncCompileThreadCount(void *ctx, unsigned n) { (void)ctx; (void)n; return AGS_FAILURE; }

/* ---- GFSDK_SSAO_D3D11.win64.dll: HBAO+ forced off. The game stores the
 * context and only turns HBAO+ on when it is non-NULL (0x141705ca0), so a
 * NULL context with a failure status disables it cleanly. Status 1 is
 * GFSDK_SSAO_VERSION_MISMATCH-class; any non-zero value is "not OK". */
static int w64_GFSDK_SSAO_CreateContext_D3D11(void *dev, void **ppContext, const void *heap, const void *version) {
    (void)dev; (void)heap; (void)version; W64_ONCE("GFSDK_SSAO_CreateContext_D3D11 -> fail (HBAO+ off)");
    if (ppContext) *ppContext = NULL;
    return 1;
}

/* ---- crs-client.dll: Sony crash-report service. false -> "CrsClient::
 * startHandler() failed", the game runs without the reporter. */
static uint8_t w64_crs_start_handler(void *a, void *b, void *c, void *d, void *e, void *f) {
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; W64_ONCE("crs_start_handler -> false"); return 0; }
static uint8_t w64_crs_notify_handler(void *a) { (void)a; return 0; }
static uint8_t w64_crs_add_attachment(const char *path, void *b) { (void)path; (void)b; return 0; }
static const char *w64_crs_get_client_id(void) { return ""; }
static const char *w64_crs_get_report_id(void) { return ""; }
/* sce::StructuredData (C++, thiscall in rcx): a static dummy object whose
 * methods do nothing. */
static uint64_t g_sd_dummy[8];
static void *w64_sce_GetStructuredData(void) { return g_sd_dummy; }
static void  w64_sce_addValue(void *self, const char *k, const char *v) { (void)self; (void)k; (void)v; }
static void  w64_sce_endStructuredData(void *self) { (void)self; }

/* ---- faultrep.dll / dbghelp.dll: no Windows error reporting, no symbols. */
static int  w64_ReportFault(void *ep, DWORD mode) { (void)ep; (void)mode; return 0; }
static BOOL w64_SymInitialize(HANDLE p, LPCSTR path, BOOL inv) { (void)p; (void)path; (void)inv; return FALSE; }
static DWORD w64_SymSetOptions(DWORD o) { return o; }
static DWORD w64_SymGetOptions(void) { return 0; }
static BOOL w64_SymSetSearchPath(HANDLE p, LPCSTR s) { (void)p; (void)s; return FALSE; }
static uint64_t w64_SymLoadModule64(HANDLE p, HANDLE f, LPCSTR i, LPCSTR m, uint64_t b, DWORD s) {
    (void)p; (void)f; (void)i; (void)m; (void)b; (void)s; return 0; }
static BOOL w64_SymFalse4(void *a, void *b, void *c, void *d) { (void)a; (void)b; (void)c; (void)d; return FALSE; }
static uint64_t w64_SymGetModuleBase64(HANDLE p, uint64_t a) { (void)p; (void)a; return 0; }
static void *w64_SymFunctionTableAccess64(HANDLE p, uint64_t a) { (void)p; (void)a; return NULL; }
static BOOL w64_StackWalk64(DWORD m, HANDLE p, HANDLE t, void *f, void *c, void *r, void *ft, void *mb, void *tr) {
    (void)m; (void)p; (void)t; (void)f; (void)c; (void)r; (void)ft; (void)mb; (void)tr; return FALSE; }
static BOOL w64_MiniDumpWriteDump(HANDLE p, DWORD pid, HANDLE f, int t, void *e, void *u, void *c) {
    (void)p; (void)pid; (void)f; (void)t; (void)e; (void)u; (void)c; return FALSE; }

/* ---- pdh.dll: only the CPU-frequency overlay. */
#define PDH_CSTATUS_NO_OBJECT ((LONG)0xC0000BB8)
static LONG w64_PdhOpenQueryW(LPCWSTR src, ULONG_PTR ud, HANDLE *q) { (void)src; (void)ud; if (q) *q = NULL; return PDH_CSTATUS_NO_OBJECT; }
static LONG w64_PdhFail4(void *a, void *b, void *c, void *d) { (void)a; (void)b; (void)c; (void)d; return PDH_CSTATUS_NO_OBJECT; }

/* ---- SETUPAPI.dll / HID.DLL: no raw HID pads (DualShock/DualSense direct
 * path). Controllers come through XInput instead. INVALID_HANDLE_VALUE ->
 * "Call to SetupDiGetClassDevsW failed", logged and ignored. */
static HANDLE w64_SetupDiGetClassDevsW(const GUID *g, LPCWSTR e, HWND w, DWORD f) {
    (void)g; (void)e; (void)w; (void)f; w64_set_last_error(ERROR_NOT_SUPPORTED); return INVALID_HANDLE_VALUE; }
static BOOL w64_SetupDiFalse(void) { w64_set_last_error(ERROR_NO_MORE_ITEMS); return FALSE; }
static BOOL w64_SetupDiDestroyDeviceInfoList(HANDLE h) { (void)h; return TRUE; }
static void w64_HidD_GetHidGuid(GUID *g) {
    static const GUID hid = {0x4D1E55B2, 0xF16F, 0x11CF, {0x88,0xCB,0x00,0x11,0x11,0x00,0x00,0x30}};
    if (g) *g = hid;
}
static BOOL w64_HidFalse(void) { return FALSE; }
#define HIDP_STATUS_INVALID_PREPARSED_DATA ((LONG)0xC0110001)
static LONG w64_HidPFail(void) { return HIDP_STATUS_INVALID_PREPARSED_DATA; }

/* ---- MFPlat.DLL / MFReadWrite.dll: Media Foundation off. Its users are
 * optional (source readers for streamed media); they fail and skip. */
static HRESULT w64_MFStartup(DWORD ver, DWORD flags) { (void)ver; (void)flags; W64_ONCE("MFStartup -> E_NOTIMPL"); return E_NOTIMPL; }
static HRESULT w64_MFFail(void) { return E_NOTIMPL; }

/* ---- Delay-loaded upscalers / frame generation (all D3D12-only; the D3D11
 * path never needs them). Kept as resolvable symbols so a delay-load thunk
 * never faults. */
static int w64_slFail(void) { return 1; }          /* sl::Result != eOk */
/* The game takes D3D12SerializeRootSignature from Streamline's interposer: the real one (vkd3d-proton). */
long d3d12br_SerializeRootSignature(const void *desc, uint32_t version, void **blob, void **err);
static uint32_t w64_slSerializeRootSignature(const void *desc, uint32_t version, void **blob, void **err) {
    return (uint32_t)d3d12br_SerializeRootSignature(desc, version, blob, err);
}
static int w64_xessFail(void) { return -1; }       /* XESS_RESULT_ERROR_UNSUPPORTED_DEVICE */
static int w64_ffxFail(void) { return 1; }         /* FFX_API_RETURN_ERROR */

#define F(dll, name, fn) { dll, name, (W64Fn)fn }
const W64Shim w64_vendor_shims[] = {
    W64_SHIM("amd_ags_x64.dll", agsInitialize), W64_SHIM("amd_ags_x64.dll", agsDeInitialize),
    W64_SHIM("amd_ags_x64.dll", agsDriverExtensionsDX11_CreateDevice),
    W64_SHIM("amd_ags_x64.dll", agsDriverExtensionsDX11_SetDiskShaderCacheEnabled),
    W64_SHIM("amd_ags_x64.dll", agsDriverExtensionsDX11_SetMaxAsyncCompileThreadCount),
    W64_SHIM("GFSDK_SSAO_D3D11.win64.dll", GFSDK_SSAO_CreateContext_D3D11),
    W64_SHIM("crs-client.dll", crs_start_handler), W64_SHIM("crs-client.dll", crs_notify_handler),
    W64_SHIM("crs-client.dll", crs_add_attachment), W64_SHIM("crs-client.dll", crs_get_client_id),
    W64_SHIM("crs-client.dll", crs_get_report_id),
    F("crs-client.dll", "?GetStructuredData@StructuredData@sce@@YAPEAV112@XZ", w64_sce_GetStructuredData),
    F("crs-client.dll", "?addValue@StructuredData@1sce@@QEAAXPEBD0@Z", w64_sce_addValue),
    F("crs-client.dll", "?endStructuredData@StructuredData@1sce@@QEAAXXZ", w64_sce_endStructuredData),
    W64_SHIM("faultrep.dll", ReportFault),
    W64_SHIM("dbghelp.dll", SymInitialize), W64_SHIM("dbghelp.dll", SymSetOptions), W64_SHIM("dbghelp.dll", SymGetOptions),
    W64_SHIM("dbghelp.dll", SymSetSearchPath), W64_SHIM("dbghelp.dll", SymLoadModule64),
    F("dbghelp.dll", "SymGetModuleInfo64", w64_SymFalse4), F("dbghelp.dll", "SymGetSymFromAddr64", w64_SymFalse4),
    F("dbghelp.dll", "SymGetLineFromAddr64", w64_SymFalse4), W64_SHIM("dbghelp.dll", SymGetModuleBase64),
    W64_SHIM("dbghelp.dll", SymFunctionTableAccess64), W64_SHIM("dbghelp.dll", StackWalk64),
    W64_SHIM("dbghelp.dll", MiniDumpWriteDump),
    W64_SHIM("pdh.dll", PdhOpenQueryW), F("pdh.dll", "PdhAddCounterW", w64_PdhFail4), F("pdh.dll", "PdhCollectQueryData", w64_PdhFail4),
    F("pdh.dll", "PdhGetFormattedCounterValue", w64_PdhFail4), F("pdh.dll", "PdhCloseQuery", w64_PdhFail4),
    W64_SHIM("SETUPAPI.dll", SetupDiGetClassDevsW), W64_SHIM("SETUPAPI.dll", SetupDiDestroyDeviceInfoList),
    F("SETUPAPI.dll", "SetupDiEnumDeviceInterfaces", w64_SetupDiFalse), F("SETUPAPI.dll", "SetupDiEnumDeviceInfo", w64_SetupDiFalse),
    F("SETUPAPI.dll", "SetupDiGetDeviceInterfaceDetailW", w64_SetupDiFalse), F("SETUPAPI.dll", "SetupDiGetDeviceRegistryPropertyW", w64_SetupDiFalse),
    F("SETUPAPI.dll", "SetupDiGetDeviceInstanceIdW", w64_SetupDiFalse), F("SETUPAPI.dll", "SetupDiGetDeviceInterfacePropertyW", w64_SetupDiFalse),
    F("SETUPAPI.dll", "SetupDiOpenDeviceInterfaceW", w64_SetupDiFalse),
    W64_SHIM("HID.DLL", HidD_GetHidGuid),
    F("HID.DLL", "HidD_GetAttributes", w64_HidFalse), F("HID.DLL", "HidD_GetFeature", w64_HidFalse), F("HID.DLL", "HidD_SetFeature", w64_HidFalse),
    F("HID.DLL", "HidD_GetPreparsedData", w64_HidFalse), F("HID.DLL", "HidD_FreePreparsedData", w64_HidFalse),
    F("HID.DLL", "HidD_GetManufacturerString", w64_HidFalse), F("HID.DLL", "HidD_GetProductString", w64_HidFalse),
    F("HID.DLL", "HidD_GetSerialNumberString", w64_HidFalse),
    F("HID.DLL", "HidP_GetCaps", w64_HidPFail), F("HID.DLL", "HidP_GetValueCaps", w64_HidPFail),
    W64_SHIM("MFPlat.DLL", MFStartup), F("MFPlat.DLL", "MFCreateSourceResolver", w64_MFFail),
    F("MFPlat.DLL", "MFCreateAsyncResult", w64_MFFail), F("MFPlat.DLL", "MFInvokeCallback", w64_MFFail),
    F("MFReadWrite.dll", "MFCreateSourceReaderFromByteStream", w64_MFFail),
    F("MFReadWrite.dll", "MFCreateSourceReaderFromMediaSource", w64_MFFail),
    F("sl.interposer.dll", "slInit", w64_slFail), F("sl.interposer.dll", "slShutdown", w64_slFail),
    F("sl.interposer.dll", "slIsFeatureSupported", w64_slFail), F("sl.interposer.dll", "slSetFeatureLoaded", w64_slFail),
    F("sl.interposer.dll", "slGetFeatureFunction", w64_slFail), F("sl.interposer.dll", "slGetNewFrameToken", w64_slFail),
    F("sl.interposer.dll", "slEvaluateFeature", w64_slFail), F("sl.interposer.dll", "slSetTag", w64_slFail),
    F("sl.interposer.dll", "slSetD3DDevice", w64_slFail), F("sl.interposer.dll", "slSetConstants", w64_slFail),
    F("sl.interposer.dll", "slFreeResources", w64_slFail), F("sl.interposer.dll", "D3D12SerializeRootSignature", w64_slSerializeRootSignature),
    F("libxess.dll", "xessD3D12Init", w64_xessFail), F("libxess.dll", "xessD3D12CreateContext", w64_xessFail),
    F("libxess.dll", "xessD3D12Execute", w64_xessFail), F("libxess.dll", "xessDestroyContext", w64_xessFail),
    F("libxess.dll", "xessGetInputResolution", w64_xessFail), F("libxess.dll", "xessSetVelocityScale", w64_xessFail),
    F("amd_fidelityfx_dx12.dll", "ffxCreateContext", w64_ffxFail), F("amd_fidelityfx_dx12.dll", "ffxDestroyContext", w64_ffxFail),
    F("amd_fidelityfx_dx12.dll", "ffxConfigure", w64_ffxFail), F("amd_fidelityfx_dx12.dll", "ffxQuery", w64_ffxFail),
    F("amd_fidelityfx_dx12.dll", "ffxDispatch", w64_ffxFail),
    { NULL, NULL, NULL }
};
