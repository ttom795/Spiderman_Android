# Spider-Man.exe imports: what the 64-bit runtime must provide

Produced by the IMPORTS thread from `Spider-Man.exe` (PE32+ x86-64, SHA-1 `ce47681b0fe8fbe1e10147c5e37de2248b341a22`).
All addresses are virtual addresses in that exe (image base 0x140000000).

## Summary

- **620 imported functions**: 575 static imports in 24 DLLs, plus 45 delay-loaded imports (bink2w64 22, sl.interposer 12, libxess 6, amd_fidelityfx_dx12 5). On top of these, about 30 DLLs are loaded by name at run time (next-but-one section).
- How the 620 are classified:

| Class | Count | Meaning |
|---|---|---|
| REUSE | 232 | The 32-bit runtime (`runtime/*.c`) already has a shim with this name. The logic ports over; the ABI changes to 64-bit host pointers. Detected by name, so check each one when porting. |
| NEW-REAL | 144 | Must really work for boot. Not in the 32-bit runtime, or the 32-bit version is too thin. |
| STUB-SUCCEED | 94 | Return success and do nothing (or return a harmless constant). |
| STUB-FAIL | 150 | Return the failure value that sends the game down its own fallback path. Each value is checked against the exe (see notes). |

- **Stub skeletons in this folder** (64-bit, guest pointer = host pointer, plain C prototypes; how the lifter calls them is left open):
  - `win64_shim.h`: shared types, `W64Shim {dll, name, fn}` tables, and the `W64_ONCE` first-call log.
  - `stub_vendor.c`: AGS, HBAO+, crs-client, faultrep, dbghelp, pdh, SetupAPI/HID, Media Foundation, Streamline, XeSS, FFX.
  - `stub_net.c`: Winsock, WinHTTP and IP Helper, all offline.
  - `stub_steam.c`: Steam offline. Init succeeds; ContextInit/FindOrCreateUserInterface return fake interface objects.
  - `stub_bink.c`: no video for the first boot.
  - `stub_win.c`: generated table of the STUB-* entries in kernel32, user32, gdi32, advapi32, shell32, ole32 and uxtheme.
  - `dynload.c`: LoadLibrary policy (REAL or ABSENT) for every DLL name the exe loads at run time, plus the UCRT's GetProcAddress name list.

## Forcing the D3D11 renderer

There is no command-line switch or settings value for this; the exe picks the API automatically.

1. **Probe** (`0x141cab8d0`): `LoadLibraryW(L"d3d12.dll")`, then `GetProcAddress("D3D12CreateDevice")`, then `D3D12CreateDevice(adapter, 0xb000 /*FL 11_0*/, ...)`. The result goes into `caps->SetD3D12Supported(bool)` (vtable +0xd0); a ray-tracing flag goes into +0xd8.
2. **Validate Settings** (`0x141cabf4c`..`0x141cac017`): if DX12 is wanted but `caps->GetD3D12Supported()` (+0xc0) is false, it logs "DirectX12 has been disabled, it is not supported." and turns DX12 off.
3. **Device creation** (`0x141ca9f15`): `api = 2 + caps->GetD3D12Supported()`, so 3 means D3D12 and 2 means D3D11. This is passed to `NxD3DImpl::Init(api, ...)` (`0x141cbd380`, vtable `0x144f35e38`+8), which also has its own fallback: "Failed to initialize D3D12. Falling back to D3D11."

**Minimal way to force D3D11:** make `LoadLibraryW("d3d12.dll")` return NULL with `ERROR_MOD_NOT_FOUND` (`dynload.c`: d3d12.dll is ABSENT). No patch to the exe is needed for this.

**One gate to watch** (`0x141ca9d6e`..`0x141ca9e0b`): when D3D12 is unsupported, PreInit also calls `NxApp->[+0xa0]()->[+0x10](0)`. The same call with argument 0 gives Validate Settings its "DirectX11 supported" flag (`dil` at `0x141cabf69`). If it returns false, the game shows `Launcher_D3D12NotInstalled_Message` and quits. I did not resolve which class implements it; it is a feature/OS check on an object at `NxApp+0x770`. If the first boot dies with "D3D12 not supported" in the log, find out what that check reads. As a fallback, patch `0x141ca9d93` (`jne` to `jmp`) in `patch_gen`.

**What the D3D11 path needs** (`NxD3D11Driver`, vtable `0x144f36080`, init at `0x141cbd0a0`):
- It loads `d3d11.dll` **and** `D3DCompiler_47.dll`; if either fails, the driver fails.
- It then resolves `D3D11CreateDevice` and `D3DCompile`. D3DCompile builds the `vs_4_0`/`ps_4_0` `Quad*` shaders (QuadVertexShader, QuadPixelShaderColor, Border, Texture, Gamma, GammaHDR).
- So D3DCompile must work. Options: (a) lift the uploaded `d3dcompiler_47.dll`, as the LEGO port did with D3DCompiler_43; (b) implement `D3DCompile` with vkd3d-shader's HLSL to DXBC (SM4) compiler, which is enough for six simple shaders; (c) ship precompiled DXBC for those six shaders, keyed by a hash of their source. For the first boot, (c) or (b) is fastest.
- AGS: on an AMD driver the device comes from `agsDriverExtensionsDX11_CreateDevice`. The stub makes `agsInitialize` fail ("AGS init failed with code %d"), so plain `D3D11CreateDevice` is used.

## Other start-up checks that stop the game (from `NxAppImpl::PreInit`, `0x141ca9650`)

| Check | Where | What the runtime must do |
|---|---|---|
| "CPU does not support SSE 4.1" + `Launcher_Unsupported_CPU_Message` | `0x141ca9700` (`sub_141ca5720`) | The lifter's CPUID must report SSE4.1 (and SSE4.2/POPCNT to be safe). Report no AVX, so only the plain SSE code paths run. |
| Windows version | `0x141ca985a`..`0x141ca9a9a` | The detected version (`NxApp+0xd24/0xd28/0xd2c`) must be at least 10.0 build 18363 (0x47bb). Report **10.0.19045** consistently in four places: `GetVersionExW`, the runtime-loaded `version.dll` (GetFileVersionInfo on a system module), `ntdll` if asked, and the registry at `HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion` (`CurrentMajorVersionNumber`=10, `CurrentMinorVersionNumber`=0, `CurrentBuild`="19045"). If they disagree, the game logs "Windows version detection mismatch". |
| "Failed to initialize settings." | `0x141ca9a47` | The registry emulation must serve `HKCU\Software\Insomniac Games\Marvel's Spider-Man Remastered`. This uses RegOpenKeyExA/RegQueryValueExA/RegCreateKeyExA/RegSetValueExA in `0x141cf9720`..`0x141cfb3d0`. Value names include ExclusiveFullscreen, FullscreenWidth/Height, TextureQuality, ShadowQuality, AmbientOcclusionQuality, UpscaleMethod, FrameGen, RTReflections and others (string list from `0x144f411b8`, next to the NxSettingsImpl code). Seed this key with the lowest settings: AO not HBAO+, no RT, no upscaler. |
| "Failed to initialize Steam..." | Steam init | `SteamAPI_Init` returns true; `ISteamApps::BIsSubscribed` returns true, otherwise "Not subscribed to app." appears. |
| Config dialog | `DialogBoxParamW` callers at `0x141d0aa30`, `0x141d0d0ba` | Start the exe with **`-nolauncher`** (a flag the exe accepts), so the Nixxes config dialog never opens. `DialogBoxParamW` returns -1 anyway. |
| Single instance | `CreateMutexW`/`OpenMutexW` | `OpenMutexW` returns NULL; `CreateMutexW` must be real (GetLastError 0, not ERROR_ALREADY_EXISTS). |

Other command-line flags in the exe that are useful here: `-nolauncher`, `-noStreamline`, `-disablesteamoverlay`, `-max_job_threads`, `-custom_affinity`, `-no_rumble`, `-fixed30hz`, `-reducedtextureheap`. The last one may help on low-RAM phones; untested.

## Boot-critical NEW-REAL work, by risk

1. **C++ exception and unwind support** (`RtlLookupFunctionEntry`, `RtlVirtualUnwind`, `RtlUnwindEx`, `RtlPcToFileHeader`, `RtlCaptureContext`, `RaiseException`; also `__C_specific_handler` and `__CxxFrameHandler3/4` inside the exe). These depend on how the lifter maps guest frames and `.pdata` unwind info. Decide this together with tools/lift64. bink2w64 and d3dcompiler_47 import the same functions.
2. **D3DCompile** (see above): without it there is no D3D11 device.
3. **Registry emulation**, both A and W APIs, with the seeded values above.
4. **Threads and synchronisation** at 64 bits: Fls*, the thread-pool family (work, timer and wait; 14 functions), SRW locks, condition variables, `InitOnceExecuteOnce`, `WaitForMultipleObjectsEx`, `QueueUserAPC`, waitable timers, `GetLogicalProcessorInformationEx` (used to size the job system; report the phone's cores honestly) and `GetCurrentProcessorNumber`.
5. **File I/O** for the archives: CreateFileW, ReadFile with OVERLAPPED plus `GetOverlappedResult(Ex)`, `SetFilePointerEx`, `GetFileInformationByHandleEx`, FindFirstFileExW. Paths are case-insensitive over the game folder. Archive streaming is the hot path for frame rate.
6. **bcrypt AES-GCM** (`0x14169eb30` opens "AES" with ChainingModeGCM; Encrypt/Decrypt/ImportKey/ExportKey). It is used near "Decryption error", "Missing decryption header/footer" and "SAVE:Transfer: Encrypt failed". If any game data is encrypted, boot depends on it, so implement it for real (for example with mbedTLS). `BCryptGenRandom` maps to getrandom.
7. **XAudio2 (XAudio2_9.dll, `XAudio2Create`)** is Wwise's output. FAudio (zlib licence) implements the XAudio2 API and would drop in. A failing XAudio2Create might also let Wwise run silent; untested.
8. **Window and message loop**: CreateWindowExW, RegisterClassExW, PeekMessageW/DispatchMessageW calling the guest WndProc, Get/SetWindowLongPtrW, MonitorFromWindow/GetMonitorInfoW, EnumDisplaySettingsW. Build these over the SDL window, as the 32-bit `user32.c` does.
9. **Steam ContextInit**: it calls guest code (the accessor's init function), so it needs a guest-call entry from the runtime (`w64_call_guest1`).

## Runtime-loaded DLLs (LoadLibrary + GetProcAddress)

| DLL | Policy | Functions the exe asks for | Why |
|---|---|---|---|
| d3d11.dll | REAL (dxvk) | D3D11CreateDevice | DX11 path |
| dxgi.dll | REAL (dxvk) | CreateDXGIFactory, CreateDXGIFactory1, CreateDXGIFactory2 | "Failed to load dxgi.dll." is fatal |
| D3DCompiler_47.dll | REAL | D3DCompile | required by NxD3D11Driver |
| d3d12.dll | ABSENT | D3D12CreateDevice, D3D12SerializeRootSignature, D3D12SerializeVersionedRootSignature, D3D12EnableExperimentalFeatures, D3D12SDKVersion/D3D12SDKPath (exports) | forces D3D11 |
| dstorage.dll | ABSENT | DStorageGetFactory | DirectStorage off |
| XInput1_4 / 1_3 / 9_1_0 | REAL | XInputGetState, XInputSetState, XInputGetCapabilities | controllers; "ERROR: Could not find Xinput library." otherwise |
| XAudio2_9 (then 2_8, 2_7 via COM) | REAL (2_9 only) | XAudio2Create | Wwise output |
| version.dll | REAL | GetFileVersionInfoSizeW, GetFileVersionInfoW, VerQueryValueW | OS version check |
| ntdll.dll | REAL | Rtl* (RtlCaptureStackBackTrace etc.) | crash/callstack code |
| api-ms-win-core-synch-l1-2-0, kernel32 (UCRT) | REAL | see `w64_ucrt_dynamic_names` in dynload.c | UCRT down-level probing |
| api-ms-win-core-winrt-l1-1-0 | ABSENT | RoInitialize, RoUninitialize, RoGetActivationFactory, WindowsCreateStringReference | no WinRT |
| nvapi64.dll | ABSENT | nvapi_QueryInterface | "Failed to load NVAPI" (no 3D Vision, HDR or Surround) |
| atiadlxx / atiadlxy | ABSENT | ADL_Main_Control_Create, ADL_Adapter_*, ADL_Display_* | ADL off |
| atidxx64, nvldumd(x), nvpowerapi | ABSENT | (driver probes) | |
| nvngx_dlss / nvngx / _nvngx | ABSENT | NVSDK_NGX_D3D12_* (D3D12 only) | DLSS off |
| sl.interposer.dll, ssl.dlss_g.dll | ABSENT | slInit... (also delay-imported) | "Streamline lib ... could not be found" |
| libxess.dll | ABSENT | xessD3D12* | "Disabling XeSS as it is not supported" |
| amd_fidelityfx_dx12.dll | ABSENT | ffx* | "Disabling FSR as it is not supported" |
| gattaca.dll | ABSENT | wwsAcxAkw2CreateSeismixFX(Params) | Wwise effect plug-in; its effect is missing |
| wintrust / crypt32 / cryptbase / cryptnet / msasn1 / wldp / mscoree / devobj / drvstore | ABSENT | WinVerifyTrust, Cert*, CryptMsg* | Streamline signature check and probes only |

`hkCompatFormats` (from the parent's list) is a Havok string (`$hkCompatFormats`), not a DLL.

## Imports of the two uploaded DLLs (for lifting later)

- **bink2w64.dll** (PE32+ DLL; 108 imports): KERNEL32 86, USER32 8, ole32 4 (CoCreateInstance for XAudio2), WINMM 10 (waveOut*). It uses its own C++ exception and unwind (RtlUnwindEx, RtlVirtualUnwind, RtlLookupFunctionEntry, RtlCaptureContext) and AddVectoredExceptionHandler, and creates its own threads (CreateThread, semaphores, mutexes). Almost everything is already in the REUSE/NEW-REAL kernel32 set. New: waveOut* (can stay stubbed, since the game uses BinkOpenXAudio2) and GetWindowsDirectoryA/GetSystemDirectoryA.
- **d3dcompiler_47.dll** (PE32+ DLL; 198 imports): msvcrt 117 (the old msvcrt.dll CRT, including `__CxxFrameHandler3`, `__C_specific_handler`, `_CxxThrowException`, and math functions), KERNEL32 68 (file mapping: CreateFileMappingW, MapViewOfFile(Ex), FlushViewOfFile, UnmapViewOfFile; TLS; LoadLibraryExW), ADVAPI32 12 (CryptAcquireContextW/CreateHash/HashData/GetHashParam for shader hashing; Reg* for debug switches), RPCRT4 1 (UuidCreate). It needs a 64-bit msvcrt shim layer; the 32-bit `runtime/msvcrt.c` covers most names.

## Full table, by DLL

Column "32-bit file" shows where the current runtime implements the name (REUSE).

### steam_api64.dll (10: NEW-REAL 2, REUSE 1, STUB-SUCCEED 7)

| Function | Class | 32-bit file | Notes |
|---|---|---|---|
| `SteamAPI_RestartAppIfNecessary` | STUB-SUCCEED |  | false |
| `SteamAPI_IsSteamRunning` | STUB-SUCCEED |  | true |
| `SteamAPI_RunCallbacks` | STUB-SUCCEED |  | no-op |
| `SteamAPI_Shutdown` | STUB-SUCCEED |  | no-op |
| `SteamAPI_Init` | REUSE | marvel_shims.c | true (else "Failed to initialize Steam..." and exit) |
| `SteamAPI_UnregisterCallback` | STUB-SUCCEED |  |  |
| `SteamAPI_RegisterCallback` | STUB-SUCCEED |  | store, never fire |
| `SteamInternal_FindOrCreateUserInterface` | NEW-REAL |  | fake objects per version string (SteamUser021/023, SteamApps008, SteamUtils010, SteamFriends017, SteamInput006, SteamController008, STEAMUSERSTATS012, STEAMREMOTESTORAGE016, SCREENSHOTS003) |
| `SteamInternal_ContextInit` | NEW-REAL |  | NEW-REAL: run the context init callback once, return the context |
| `SteamAPI_GetHSteamUser` | STUB-SUCCEED |  | 1 |

### WINHTTP.dll (11: STUB-FAIL 11)

| Function | Class | 32-bit file | Notes |
|---|---|---|---|
| `WinHttpConnect` | STUB-FAIL |  |  |
| `WinHttpSendRequest` | STUB-FAIL |  |  |
| `WinHttpReceiveResponse` | STUB-FAIL |  |  |
| `WinHttpQueryHeaders` | STUB-FAIL |  |  |
| `WinHttpOpenRequest` | STUB-FAIL |  |  |
| `WinHttpAddRequestHeaders` | STUB-FAIL |  |  |
| `WinHttpQueryDataAvailable` | STUB-FAIL |  |  |
| `WinHttpReadData` | STUB-FAIL |  |  |
| `WinHttpCloseHandle` | STUB-FAIL |  |  |
| `WinHttpOpen` | STUB-FAIL |  | NULL + ERROR_WINHTTP_INTERNAL_ERROR: no network |
| `WinHttpSetStatusCallback` | STUB-FAIL |  |  |

### amd_ags_x64.dll (5: STUB-FAIL 4, STUB-SUCCEED 1)

| Function | Class | 32-bit file | Notes |
|---|---|---|---|
| `agsDriverExtensionsDX11_SetDiskShaderCacheEnabled` | STUB-FAIL |  | AGS_FAILURE |
| `agsDriverExtensionsDX11_SetMaxAsyncCompileThreadCount` | STUB-FAIL |  | AGS_FAILURE |
| `agsDeInitialize` | STUB-SUCCEED |  | AGS_SUCCESS |
| `agsInitialize` | STUB-FAIL |  | return AGS_FAILURE (1), *context=NULL -> "AGS init failed", plain D3D11CreateDevice |
| `agsDriverExtensionsDX11_CreateDevice` | STUB-FAIL |  | AGS_FAILURE (never called after failed init) |

### crs-client.dll (8: STUB-FAIL 5, STUB-SUCCEED 3)

| Function | Class | 32-bit file | Notes |
|---|---|---|---|
| `?endStructuredData@StructuredData@1sce@@QEAAXXZ` | STUB-SUCCEED |  | no-op |
| `?GetStructuredData@StructuredData@sce@@YAPEAV112@XZ` | STUB-SUCCEED |  | pointer to a static dummy object |
| `crs_notify_handler` | STUB-FAIL |  | false |
| `crs_get_report_id` | STUB-FAIL |  | "" |
| `crs_get_client_id` | STUB-FAIL |  | "" |
| `crs_add_attachment` | STUB-FAIL |  | false |
| `crs_start_handler` | STUB-FAIL |  | false -> "CrsClient::startHandler() failed", crash reporter off |
| `?addValue@StructuredData@1sce@@QEAAXPEBD0@Z` | STUB-SUCCEED |  | no-op |

### GFSDK_SSAO_D3D11.win64.dll (1: STUB-FAIL 1)

| Function | Class | 32-bit file | Notes |
|---|---|---|---|
| `GFSDK_SSAO_CreateContext_D3D11` | STUB-FAIL |  | *ppContext=NULL, return non-zero; the game only enables HBAO+ when the context is non-NULL (0x141705ca0) |

### SETUPAPI.dll (9: STUB-FAIL 9)

| Function | Class | 32-bit file | Notes |
|---|---|---|---|
| `SetupDiOpenDeviceInterfaceW` | STUB-FAIL |  |  |
| `SetupDiGetDeviceRegistryPropertyW` | STUB-FAIL |  |  |
| `SetupDiGetClassDevsW` | STUB-FAIL |  | INVALID_HANDLE_VALUE -> "Call to SetupDiGetClassDevsW failed" (logged, non-fatal) |
| `SetupDiGetDeviceInstanceIdW` | STUB-FAIL |  |  |
| `SetupDiEnumDeviceInterfaces` | STUB-FAIL |  |  |
| `SetupDiGetDeviceInterfacePropertyW` | STUB-FAIL |  |  |
| `SetupDiGetDeviceInterfaceDetailW` | STUB-FAIL |  |  |
| `SetupDiDestroyDeviceInfoList` | STUB-FAIL |  |  |
| `SetupDiEnumDeviceInfo` | STUB-FAIL |  |  |

### faultrep.dll (1: STUB-FAIL 1)

| Function | Class | 32-bit file | Notes |
|---|---|---|---|
| `ReportFault` | STUB-FAIL |  | 0 |

### WS2_32.dll (32: STUB-FAIL 21, STUB-SUCCEED 11)

| Function | Class | 32-bit file | Notes |
|---|---|---|---|
| `inet_ntoa` | STUB-SUCCEED | marvel_shims.c |  |
| `WSAPoll` | STUB-FAIL |  |  |
| `ntohl` | STUB-SUCCEED |  |  |
| `htonl` | STUB-SUCCEED |  |  |
| `freeaddrinfo` | STUB-FAIL |  |  |
| `getaddrinfo` | STUB-FAIL |  |  |
| `gethostbyname` | STUB-FAIL | marvel_shims.c |  |
| `WSAStartup` | STUB-SUCCEED | marvel_shims.c |  |
| `WSASocketW` | STUB-FAIL |  |  |
| `ntohs` | STUB-SUCCEED | marvel_shims.c |  |
| `listen` | STUB-FAIL | marvel_shims.c |  |
| `htons` | STUB-SUCCEED | marvel_shims.c |  |
| `getsockname` | STUB-FAIL |  |  |
| `recv` | STUB-FAIL | marvel_shims.c |  |
| `ioctlsocket` | STUB-FAIL | marvel_shims.c |  |
| `bind` | STUB-FAIL | marvel_shims.c |  |
| `recvfrom` | STUB-FAIL |  |  |
| `select` | STUB-FAIL | marvel_shims.c |  |
| `setsockopt` | STUB-FAIL | marvel_shims.c |  |
| `shutdown` | STUB-FAIL | marvel_shims.c |  |
| `socket` | STUB-FAIL | marvel_shims.c |  |
| `WSAGetLastError` | STUB-SUCCEED | marvel_shims.c |  |
| `send` | STUB-FAIL | marvel_shims.c |  |
| `sendto` | STUB-FAIL |  |  |
| `__WSAFDIsSet` | STUB-SUCCEED | marvel_shims.c |  |
| `accept` | STUB-FAIL | marvel_shims.c |  |
| `inet_pton` | STUB-SUCCEED |  |  |
| `inet_ntop` | STUB-SUCCEED |  |  |
| `gethostname` | STUB-FAIL | marvel_shims.c |  |
| `connect` | STUB-FAIL | marvel_shims.c |  |
| `closesocket` | STUB-FAIL | marvel_shims.c |  |
| `WSACleanup` | STUB-SUCCEED | marvel_shims.c |  |

### dbghelp.dll (12: STUB-FAIL 12)

| Function | Class | 32-bit file | Notes |
|---|---|---|---|
| `SymGetModuleBase64` | STUB-FAIL |  |  |
| `SymGetLineFromAddr64` | STUB-FAIL |  |  |
| `SymGetOptions` | STUB-FAIL |  |  |
| `SymSetSearchPath` | STUB-FAIL |  |  |
| `SymGetSymFromAddr64` | STUB-FAIL |  |  |
| `StackWalk64` | STUB-FAIL |  | FALSE |
| `SymInitialize` | STUB-FAIL |  | FALSE |
| `SymSetOptions` | STUB-FAIL |  |  |
| `SymLoadModule64` | STUB-FAIL |  |  |
| `SymFunctionTableAccess64` | STUB-FAIL |  |  |
| `SymGetModuleInfo64` | STUB-FAIL |  |  |
| `MiniDumpWriteDump` | STUB-FAIL | obse.c |  |

### IPHLPAPI.DLL (2: STUB-FAIL 2)

| Function | Class | 32-bit file | Notes |
|---|---|---|---|
| `GetAdaptersAddresses` | STUB-FAIL |  | ERROR_NO_DATA |
| `GetIpForwardTable` | STUB-FAIL |  | ERROR_NO_DATA |

### WINMM.dll (4: NEW-REAL 1, REUSE 3)

| Function | Class | 32-bit file | Notes |
|---|---|---|---|
| `timeBeginPeriod` | REUSE | misc.c |  |
| `timeEndPeriod` | REUSE | misc.c |  |
| `timeGetTime` | REUSE | misc.c |  |
| `timeGetDevCaps` | NEW-REAL |  | {1, 1000000} |

### pdh.dll (5: STUB-FAIL 5)

| Function | Class | 32-bit file | Notes |
|---|---|---|---|
| `PdhOpenQueryW` | STUB-FAIL |  | PDH_CSTATUS_NO_OBJECT (CPU-frequency overlay only) |
| `PdhAddCounterW` | STUB-FAIL |  |  |
| `PdhCollectQueryData` | STUB-FAIL |  |  |
| `PdhCloseQuery` | STUB-FAIL |  |  |
| `PdhGetFormattedCounterValue` | STUB-FAIL |  |  |

### HID.DLL (11: STUB-FAIL 10, STUB-SUCCEED 1)

| Function | Class | 32-bit file | Notes |
|---|---|---|---|
| `HidP_GetCaps` | STUB-FAIL |  |  |
| `HidP_GetValueCaps` | STUB-FAIL |  |  |
| `HidD_GetAttributes` | STUB-FAIL |  |  |
| `HidD_GetFeature` | STUB-FAIL |  |  |
| `HidD_GetHidGuid` | STUB-SUCCEED |  | GUID_DEVINTERFACE_HID |
| `HidD_GetPreparsedData` | STUB-FAIL |  |  |
| `HidD_FreePreparsedData` | STUB-FAIL |  |  |
| `HidD_SetFeature` | STUB-FAIL |  |  |
| `HidD_GetManufacturerString` | STUB-FAIL |  |  |
| `HidD_GetProductString` | STUB-FAIL |  |  |
| `HidD_GetSerialNumberString` | STUB-FAIL |  |  |

### MFPlat.DLL (4: STUB-FAIL 4)

| Function | Class | 32-bit file | Notes |
|---|---|---|---|
| `MFInvokeCallback` | STUB-FAIL |  |  |
| `MFCreateSourceResolver` | STUB-FAIL |  |  |
| `MFCreateAsyncResult` | STUB-FAIL |  |  |
| `MFStartup` | STUB-FAIL |  | E_NOTIMPL (0x80004001): MF source readers fail, feature skipped |

### MFReadWrite.dll (2: STUB-FAIL 2)

| Function | Class | 32-bit file | Notes |
|---|---|---|---|
| `MFCreateSourceReaderFromByteStream` | STUB-FAIL |  |  |
| `MFCreateSourceReaderFromMediaSource` | STUB-FAIL |  |  |

### bcrypt.dll (11: NEW-REAL 11)

| Function | Class | 32-bit file | Notes |
|---|---|---|---|
| `BCryptEncrypt` | NEW-REAL |  |  |
| `BCryptGetProperty` | NEW-REAL |  |  |
| `BCryptDecrypt` | NEW-REAL |  |  |
| `BCryptExportKey` | NEW-REAL |  |  |
| `BCryptCloseAlgorithmProvider` | NEW-REAL |  |  |
| `BCryptGenerateSymmetricKey` | NEW-REAL |  |  |
| `BCryptImportKey` | NEW-REAL |  |  |
| `BCryptDestroyKey` | NEW-REAL |  |  |
| `BCryptSetProperty` | NEW-REAL |  |  |
| `BCryptGenRandom` | NEW-REAL |  | getrandom() |
| `BCryptOpenAlgorithmProvider` | NEW-REAL |  | AES only; ChainingModeGCM. Used by save transfer / decryption paths: implement AES-GCM for real (mbedTLS/BearSSL) |

### KERNEL32.dll (284: NEW-REAL 84, REUSE 171, STUB-FAIL 17, STUB-SUCCEED 12)

| Function | Class | 32-bit file | Notes |
|---|---|---|---|
| `GetFileInformationByHandleEx` | NEW-REAL |  |  |
| `CloseThreadpoolWait` | NEW-REAL |  |  |
| `CloseThreadpoolTimer` | NEW-REAL |  |  |
| `WaitForThreadpoolTimerCallbacks` | NEW-REAL |  |  |
| `SetThreadpoolTimer` | NEW-REAL |  |  |
| `CreateThreadpoolTimer` | NEW-REAL |  |  |
| `CloseThreadpoolWork` | NEW-REAL |  |  |
| `SubmitThreadpoolWork` | NEW-REAL |  |  |
| `CreateThreadpoolWork` | NEW-REAL |  | thread pool on a host worker pool |
| `FreeLibraryWhenCallbackReturns` | NEW-REAL |  | no-op |
| `GetCurrentProcessorNumber` | NEW-REAL |  | sched_getcpu() |
| `LCMapStringEx` | NEW-REAL |  |  |
| `CreateSemaphoreExW` | NEW-REAL |  |  |
| `SleepConditionVariableSRW` | REUSE | kernel32.c |  |
| `InitOnceExecuteOnce` | NEW-REAL |  |  |
| `FlsFree` | NEW-REAL |  |  |
| `FlsSetValue` | NEW-REAL |  |  |
| `FlsGetValue` | NEW-REAL |  |  |
| `FlsAlloc` | NEW-REAL |  | CRT per-thread data; callback on thread exit |
| `SetFileInformationByHandle` | NEW-REAL |  |  |
| `GetStringTypeW` | REUSE | kernel32.c |  |
| `InitializeCriticalSectionEx` | REUSE | kernel32.c |  |
| `SwitchToThread` | REUSE | kernel32.c |  |
| `CreateSymbolicLinkW` | STUB-FAIL |  | FALSE, ERROR_PRIVILEGE_NOT_HELD |
| `CompareStringEx` | NEW-REAL |  |  |
| `GetCPInfo` | REUSE | kernel32.c |  |
| `InitializeSListHead` | REUSE | kernel32.c |  |
| `RtlLookupFunctionEntry` | NEW-REAL |  | LIFTER-COUPLED: C++ EH/unwind over the guest .pdata; must match the lifter exception model |
| `RtlVirtualUnwind` | NEW-REAL |  | LIFTER-COUPLED |
| `UnhandledExceptionFilter` | REUSE | kernel32.c |  |
| `IsProcessorFeaturePresent` | REUSE | kernel32.c |  |
| `GetStartupInfoW` | REUSE | kernel32.c |  |
| `RtlUnwindEx` | NEW-REAL |  | LIFTER-COUPLED |
| `RtlPcToFileHeader` | NEW-REAL |  | LIFTER-COUPLED (return image base for guest PCs) |
| `InterlockedPushEntrySList` | REUSE | kernel32.c |  |
| `InterlockedFlushSList` | REUSE | kernel32.c |  |
| `RtlUnwind` | REUSE | kernel32.c |  |
| `ExitThread` | REUSE | kernel32.c |  |
| `FreeLibraryAndExitThread` | NEW-REAL |  |  |
| `GetDriveTypeW` | NEW-REAL |  | DRIVE_FIXED |
| `GetFileInformationByHandle` | REUSE | kernel32.c |  |
| `GetFileType` | REUSE | kernel32.c |  |
| `PeekNamedPipe` | STUB-FAIL |  | FALSE |
| `SystemTimeToTzSpecificLocalTime` | NEW-REAL |  |  |
| `CreatePipe` | REUSE | kernel32.c |  |
| `GetConsoleMode` | REUSE | kernel32.c |  |
| `ReadConsoleW` | REUSE | kernel32.c |  |
| `HeapReAlloc` | REUSE | kernel32.c |  |
| `EncodePointer` | REUSE | kernel32.c |  |
| `LoadLibraryExA` | NEW-REAL |  | module table: real for d3d11/dxgi/xinput/xaudio2/version/D3DCompiler; NULL for d3d12, dstorage, nvapi64, amd libs, sl/xess/ffx, gattaca |
| `DecodePointer` | REUSE | kernel32.c |  |
| `HeapQueryInformation` | NEW-REAL |  |  |
| `GetDateFormatW` | NEW-REAL |  |  |
| `GetTimeFormatW` | NEW-REAL |  |  |
| `CompareStringW` | REUSE | kernel32.c |  |
| `LCMapStringW` | REUSE | kernel32.c |  |
| `IsValidLocale` | REUSE | kernel32.c |  |
| `GetUserDefaultLCID` | REUSE | kernel32.c |  |
| `EnumSystemLocalesW` | REUSE | kernel32.c |  |
| `GetConsoleCP` | REUSE | kernel32.c |  |
| `TerminateThread` | STUB-FAIL |  | FALSE (never used at runtime) |
| `SetCurrentDirectoryW` | NEW-REAL |  |  |
| `IsValidCodePage` | REUSE | kernel32.c |  |
| `GetACP` | REUSE | kernel32.c |  |
| `GetOEMCP` | REUSE | kernel32.c |  |
| `SetConsoleCtrlHandler` | REUSE | kernel32.c |  |
| `FindFirstFileExW` | REUSE | kernel32.c |  |
| `GetCommandLineA` | REUSE | kernel32.c |  |
| `GetEnvironmentStringsW` | REUSE | kernel32.c |  |
| `FreeEnvironmentStringsW` | REUSE | kernel32.c |  |
| `GetProcessHeap` | REUSE | kernel32.c |  |
| `FlushProcessWriteBuffers` | REUSE | kernel32.c |  |
| `GlobalMemoryStatusEx` | NEW-REAL |  | report device RAM; game scales budgets from it |
| `GetOverlappedResultEx` | NEW-REAL |  | streaming I/O: real |
| `GetOverlappedResult` | NEW-REAL |  | streaming I/O: real (archives read with OVERLAPPED) |
| `CreateSemaphoreA` | REUSE | kernel32.c |  |
| `CreateMutexA` | REUSE | kernel32.c |  |
| `WaitForMultipleObjectsEx` | REUSE | kernel32.c |  |
| `GetLargePageMinimum` | STUB-SUCCEED |  | 0 = no large pages |
| `ReadDirectoryChangesW` | STUB-FAIL |  | FALSE (no hot reload) |
| `QueueUserAPC` | NEW-REAL |  | queue to target thread; run at its next alertable wait |
| `CancelIo` | STUB-SUCCEED |  | TRUE |
| `GetTempPathW` | NEW-REAL |  | <save>/tmp |
| `SetHandleInformation` | STUB-SUCCEED |  | TRUE |
| `VirtualQuery` | NEW-REAL |  | needed by CRT/stack probes |
| `SetThreadIdealProcessor` | STUB-SUCCEED |  | return 0 (hint) |
| `TlsFree` | REUSE | kernel32.c |  |
| `TlsAlloc` | REUSE | kernel32.c |  |
| `OutputDebugStringW` | REUSE | kernel32.c |  |
| `FileTimeToSystemTime` | REUSE | kernel32.c |  |
| `lstrcmpA` | NEW-REAL |  |  |
| `SetConsoleTitleA` | STUB-SUCCEED |  | TRUE |
| `WriteConsoleA` | REUSE | kernel32.c |  |
| `GetCurrentProcess` | REUSE | kernel32.c |  |
| `GetTickCount64` | REUSE | kernel32.c |  |
| `GetModuleHandleW` | REUSE | kernel32.c |  |
| `K32GetProcessMemoryInfo` | NEW-REAL |  | RSS from /proc/self/statm |
| `QueryPerformanceCounter` | REUSE | kernel32.c |  |
| `GetDateFormatA` | REUSE | kernel32.c |  |
| `IsDebuggerPresent` | REUSE | kernel32.c |  |
| `CloseHandle` | REUSE | kernel32.c |  |
| `GetLastError` | REUSE | kernel32.c |  |
| `CreateMutexW` | NEW-REAL |  |  |
| `OpenMutexW` | STUB-FAIL |  | NULL (single-instance check: no other instance) |
| `MultiByteToWideChar` | REUSE | kernel32.c |  |
| `SetEvent` | REUSE | kernel32.c |  |
| `ResetEvent` | REUSE | kernel32.c |  |
| `CreateEventW` | REUSE | kernel32.c |  |
| `WaitForSingleObject` | REUSE | kernel32.c |  |
| `OutputDebugStringA` | REUSE | kernel32.c |  |
| `FormatMessageA` | REUSE | kernel32.c |  |
| `Sleep` | REUSE | dispatch.c,kernel32.c |  |
| `GetCurrentProcessId` | REUSE | kernel32.c |  |
| `GetExitCodeProcess` | REUSE | kernel32.c |  |
| `CreateProcessW` | STUB-FAIL |  | FALSE (crash reporter / helper programs) |
| `GetProcessId` | NEW-REAL |  |  |
| `OpenProcess` | STUB-FAIL |  | NULL |
| `TlsGetValue` | REUSE | kernel32.c |  |
| `InitializeSRWLock` | REUSE | kernel32.c |  |
| `ReleaseSRWLockExclusive` | REUSE | kernel32.c |  |
| `AcquireSRWLockExclusive` | REUSE | kernel32.c |  |
| `TlsSetValue` | REUSE | kernel32.c |  |
| `ReleaseSemaphore` | REUSE | kernel32.c |  |
| `CreateSemaphoreW` | NEW-REAL |  |  |
| `ReleaseSRWLockShared` | REUSE | kernel32.c |  |
| `AcquireSRWLockShared` | REUSE | kernel32.c |  |
| `DeleteFileW` | REUSE | kernel32.c |  |
| `InitializeCriticalSection` | REUSE | kernel32.c |  |
| `EnterCriticalSection` | REUSE | kernel32.c |  |
| `LeaveCriticalSection` | REUSE | kernel32.c |  |
| `DeleteCriticalSection` | REUSE | kernel32.c |  |
| `CreateEventA` | REUSE | kernel32.c |  |
| `WaitForMultipleObjects` | REUSE | kernel32.c |  |
| `SetThreadPriority` | REUSE | kernel32.c |  |
| `FreeLibrary` | REUSE | kernel32.c |  |
| `GetProcAddress` | REUSE | kernel32.c |  |
| `LoadLibraryW` | REUSE | kernel32.c |  |
| `GlobalMemoryStatus` | REUSE | kernel32.c |  |
| `FindClose` | REUSE | kernel32.c |  |
| `FindFirstFileW` | NEW-REAL |  | case-insensitive over the game folder |
| `FindNextFileW` | REUSE | kernel32.c |  |
| `GetFileAttributesW` | NEW-REAL |  |  |
| `LoadLibraryA` | REUSE | kernel32.c |  |
| `WideCharToMultiByte` | REUSE | kernel32.c |  |
| `GetStdHandle` | REUSE | kernel32.c |  |
| `lstrcpyW` | REUSE | kernel32.c |  |
| `AllocConsole` | STUB-FAIL |  | FALSE |
| `GetConsoleScreenBufferInfoEx` | STUB-FAIL |  | FALSE |
| `SetConsoleScreenBufferInfoEx` | STUB-FAIL |  | FALSE |
| `SetConsoleWindowInfo` | STUB-FAIL |  | FALSE |
| `SetCurrentConsoleFontEx` | STUB-FAIL |  | FALSE |
| `GlobalSize` | NEW-REAL |  |  |
| `GlobalUnlock` | NEW-REAL |  |  |
| `GlobalLock` | NEW-REAL |  | clipboard only |
| `CreateThread` | REUSE | kernel32.c |  |
| `GetCurrentThread` | REUSE | kernel32.c |  |
| `GetCurrentThreadId` | REUSE | kernel32.c,main.c |  |
| `OpenThread` | NEW-REAL |  | pseudo handle for own threads |
| `SuspendThread` | STUB-FAIL |  | (DWORD)-1 (crash handler / profiler only) |
| `ResumeThread` | REUSE | kernel32.c |  |
| `GetThreadContext` | REUSE | kernel32.c |  |
| `SetThreadContext` | REUSE | kernel32.c |  |
| `InitializeCriticalSectionAndSpinCount` | REUSE | kernel32.c |  |
| `SetCriticalSectionSpinCount` | STUB-SUCCEED |  | return 0 |
| `TryEnterCriticalSection` | REUSE | kernel32.c |  |
| `InitializeConditionVariable` | REUSE | kernel32.c |  |
| `WakeConditionVariable` | REUSE | kernel32.c |  |
| `WakeAllConditionVariable` | REUSE | kernel32.c |  |
| `SleepConditionVariableCS` | REUSE | kernel32.c |  |
| `WaitForSingleObjectEx` | REUSE | kernel32.c |  |
| `RaiseException` | REUSE | kernel32.c | LIFTER-COUPLED (C++ throw = RaiseException 0xE06D7363) |
| `GetExitCodeThread` | REUSE | kernel32.c |  |
| `GetThreadId` | NEW-REAL |  |  |
| `GetSystemInfo` | REUSE | kernel32.c |  |
| `SetThreadAffinityMask` | REUSE | kernel32.c |  |
| `GetSystemTimeAsFileTime` | REUSE | kernel32.c |  |
| `GetEnvironmentVariableW` | NEW-REAL |  |  |
| `ExpandEnvironmentStringsW` | NEW-REAL |  |  |
| `CreateDirectoryW` | NEW-REAL |  |  |
| `CreateFileA` | REUSE | kernel32.c |  |
| `CreateFileW` | REUSE | kernel32.c |  |
| `FlushFileBuffers` | REUSE | kernel32.c |  |
| `GetFileAttributesA` | REUSE | kernel32.c |  |
| `GetFileAttributesExW` | NEW-REAL |  | archive/settings probing |
| `GetFileTime` | NEW-REAL |  |  |
| `ReadFile` | REUSE | kernel32.c |  |
| `RemoveDirectoryW` | NEW-REAL |  |  |
| `SetEndOfFile` | REUSE | kernel32.c |  |
| `SetFileAttributesA` | REUSE | kernel32.c |  |
| `SetFileAttributesW` | NEW-REAL |  |  |
| `SetFilePointer` | REUSE | kernel32.c |  |
| `SetFilePointerEx` | REUSE | kernel32.c |  |
| `WriteFile` | REUSE | kernel32.c |  |
| `GetTempPathA` | REUSE | kernel32.c |  |
| `GetTempFileNameA` | REUSE | kernel32.c |  |
| `DeviceIoControl` | STUB-FAIL |  | FALSE, ERROR_NOT_SUPPORTED |
| `GetModuleFileNameW` | REUSE | kernel32.c |  |
| `LocalFree` | REUSE | kernel32.c |  |
| `FileTimeToDosDateTime` | NEW-REAL |  |  |
| `CopyFileW` | NEW-REAL |  |  |
| `MoveFileA` | REUSE | kernel32.c |  |
| `MoveFileExW` | REUSE | kernel32.c |  |
| `SetErrorMode` | REUSE | kernel32.c |  |
| `GetModuleFileNameA` | REUSE | kernel32.c |  |
| `HeapCreate` | REUSE | kernel32.c |  |
| `HeapDestroy` | REUSE | kernel32.c |  |
| `HeapAlloc` | REUSE | kernel32.c |  |
| `HeapFree` | REUSE | kernel32.c |  |
| `HeapSize` | REUSE | kernel32.c |  |
| `VirtualAlloc` | REUSE | kernel32.c |  |
| `VirtualProtect` | REUSE | oblivion_shims.c |  |
| `VirtualFree` | REUSE | kernel32.c |  |
| `FormatMessageW` | NEW-REAL |  |  |
| `GetFullPathNameA` | REUSE | kernel32.c |  |
| `DuplicateHandle` | REUSE | kernel32.c,oblivion_shims.c |  |
| `SetLastError` | REUSE | kernel32.c |  |
| `ReleaseMutex` | REUSE | kernel32.c |  |
| `TerminateProcess` | REUSE | kernel32.c |  |
| `CreateProcessA` | REUSE | kernel32.c |  |
| `GetSystemTime` | REUSE | kernel32.c |  |
| `GetLocalTime` | NEW-REAL |  |  |
| `GetTimeZoneInformation` | REUSE | kernel32.c |  |
| `QueryPerformanceFrequency` | REUSE | kernel32.c |  |
| `LoadLibraryExW` | REUSE | kernel32.c |  |
| `LocalAlloc` | REUSE | kernel32.c |  |
| `GetVersionExW` | REUSE | kernel32.c | 10.0.19045 (must agree with registry CurrentBuild and version.dll) |
| `GetPhysicallyInstalledSystemMemory` | NEW-REAL |  | same RAM figure |
| `SetProcessWorkingSetSize` | STUB-SUCCEED |  | TRUE, no-op ("SetProcessWorkingSetSize ... MB" log) |
| `SystemTimeToFileTime` | REUSE | kernel32.c |  |
| `GetGeoInfoA` | STUB-FAIL |  | 0 |
| `GetLocaleInfoEx` | NEW-REAL |  |  |
| `DeleteFileA` | REUSE | kernel32.c |  |
| `GetFileSize` | REUSE | kernel32.c |  |
| `GetComputerNameW` | NEW-REAL |  |  |
| `RtlCaptureContext` | NEW-REAL |  | LIFTER-COUPLED |
| `K32EnumProcessModules` | REUSE | kernel32.c |  |
| `K32GetModuleBaseNameA` | NEW-REAL |  |  |
| `K32GetModuleFileNameExA` | REUSE | kernel32.c |  |
| `K32GetModuleInformation` | REUSE | kernel32.c |  |
| `CreateEventExW` | NEW-REAL |  |  |
| `SetUnhandledExceptionFilter` | REUSE | kernel32.c |  |
| `AddVectoredExceptionHandler` | STUB-SUCCEED |  | return a non-NULL cookie; handlers called only for lifted-code faults |
| `RemoveVectoredExceptionHandler` | STUB-SUCCEED |  | TRUE |
| `SetThreadExecutionState` | REUSE | kernel32.c |  |
| `GetTickCount` | REUSE | kernel32.c |  |
| `GetLocaleInfoW` | REUSE | kernel32.c |  |
| `MulDiv` | NEW-REAL |  |  |
| `SetStdHandle` | REUSE | kernel32.c |  |
| `GetCurrentDirectoryW` | NEW-REAL |  | game folder |
| `WriteConsoleW` | REUSE | kernel32.c |  |
| `GetSystemFirmwareTable` | STUB-SUCCEED |  | 0 (no table) |
| `FreeConsole` | STUB-SUCCEED |  | TRUE |
| `SetConsoleScreenBufferSize` | STUB-FAIL |  | FALSE |
| `GetConsoleWindow` | STUB-FAIL |  | NULL |
| `GetLogicalProcessorInformationEx` | NEW-REAL |  | job-thread count comes from this: report the phone cores (big+little) honestly |
| `GetProcessAffinityMask` | REUSE | kernel32.c |  |
| `SetProcessAffinityMask` | REUSE | kernel32.c |  |
| `GetModuleHandleExW` | REUSE | kernel32.c |  |
| `SetEnvironmentVariableW` | NEW-REAL |  |  |
| `ExitProcess` | REUSE | kernel32.c |  |
| `GetComputerNameA` | NEW-REAL |  | "ANDROID" |
| `GetLocaleInfoA` | REUSE | kernel32.c |  |
| `GetFileSizeEx` | REUSE | kernel32.c |  |
| `GetFullPathNameW` | REUSE | kernel32.c |  |
| `GetThreadPriority` | REUSE | kernel32.c |  |
| `GetLogicalProcessorInformation` | REUSE | kernel32.c |  |
| `CreateThreadpool` | NEW-REAL |  |  |
| `SetThreadpoolThreadMaximum` | NEW-REAL |  |  |
| `CloseThreadpool` | NEW-REAL |  |  |
| `TrySubmitThreadpoolCallback` | NEW-REAL |  |  |
| `CreateThreadpoolWait` | NEW-REAL |  |  |
| `SetThreadpoolWait` | NEW-REAL |  |  |
| `GetCommandLineW` | REUSE | kernel32.c |  |
| `GetNativeSystemInfo` | NEW-REAL |  | x64 |
| `ReadFileEx` | REUSE | kernel32.c |  |
| `WriteFileEx` | REUSE | kernel32.c |  |
| `SleepEx` | REUSE | kernel32.c |  |
| `SetWaitableTimer` | NEW-REAL |  | frame pacing |
| `CancelWaitableTimer` | NEW-REAL |  |  |
| `CreateWaitableTimerW` | NEW-REAL |  |  |
| `VerSetConditionMask` | REUSE | kernel32.c | pure function |
| `GetSystemDirectoryW` | NEW-REAL |  | C:\\Windows\\System32 (virtual) |
| `GetModuleHandleExA` | NEW-REAL |  |  |
| `VerifyVersionInfoW` | STUB-SUCCEED |  | TRUE for >= Win10 |

### USER32.dll (112: NEW-REAL 37, REUSE 30, STUB-FAIL 4, STUB-SUCCEED 41)

| Function | Class | 32-bit file | Notes |
|---|---|---|---|
| `MonitorFromWindow` | NEW-REAL |  | single monitor = phone screen |
| `GetMonitorInfoW` | NEW-REAL |  |  |
| `EnumDisplayMonitors` | REUSE | user32.c |  |
| `RegisterClipboardFormatW` | STUB-SUCCEED |  |  |
| `TrackMouseEvent` | REUSE | user32.c |  |
| `TranslateMessage` | REUSE | user32.c |  |
| `DispatchMessageW` | NEW-REAL |  | calls the guest WndProc |
| `PeekMessageW` | NEW-REAL |  | pump SDL events -> WM_* + WM_INPUT |
| `DefWindowProcW` | NEW-REAL |  |  |
| `PostQuitMessage` | REUSE | user32.c |  |
| `DestroyWindow` | REUSE | user32.c |  |
| `SetFocus` | NEW-REAL |  |  |
| `GetFocus` | NEW-REAL |  |  |
| `GetKeyState` | NEW-REAL |  |  |
| `GetForegroundWindow` | REUSE | user32.c |  |
| `SetForegroundWindow` | REUSE | user32.c |  |
| `AdjustWindowRect` | REUSE | user32.c |  |
| `SetCursor` | REUSE | user32.c |  |
| `GetCursorPos` | REUSE | user32.c |  |
| `ScreenToClient` | REUSE | user32.c |  |
| `WindowFromPoint` | STUB-SUCCEED |  |  |
| `SetWindowLongW` | NEW-REAL |  |  |
| `GetWindowLongPtrW` | NEW-REAL |  |  |
| `SetWindowLongPtrW` | NEW-REAL |  |  |
| `GetParent` | NEW-REAL |  |  |
| `GetWindowThreadProcessId` | REUSE | user32.c |  |
| `LoadCursorW` | NEW-REAL |  |  |
| `GetWindowInfo` | NEW-REAL |  |  |
| `GetMessageW` | NEW-REAL |  |  |
| `PostThreadMessageW` | NEW-REAL |  |  |
| `GetSystemMetrics` | REUSE | user32.c |  |
| `MessageBoxW` | REUSE | user32.c |  |
| `IntersectRect` | NEW-REAL |  |  |
| `SendMessageW` | NEW-REAL |  |  |
| `FlashWindowEx` | STUB-SUCCEED |  |  |
| `DialogBoxParamW` | STUB-FAIL |  | -1 (no dialog); run with -nolauncher so the config dialog is skipped |
| `EndDialog` | STUB-SUCCEED |  |  |
| `GetDlgItem` | STUB-SUCCEED |  |  |
| `SetTimer` | NEW-REAL |  |  |
| `KillTimer` | NEW-REAL |  |  |
| `SetWindowTextA` | STUB-SUCCEED |  |  |
| `GetWindowRect` | REUSE | user32.c |  |
| `GetClientRect` | REUSE | user32.c |  |
| `ShowCursor` | REUSE | user32.c |  |
| `ClientToScreen` | REUSE | user32.c |  |
| `ClipCursor` | STUB-SUCCEED |  |  |
| `SetClassLongPtrW` | STUB-SUCCEED |  |  |
| `GetCursorInfo` | STUB-SUCCEED |  |  |
| `PostMessageW` | NEW-REAL |  |  |
| `RegisterClassExW` | NEW-REAL |  |  |
| `CreateWindowExW` | NEW-REAL |  | NEW-REAL: one SDL window; HWND is a host handle |
| `SetWindowPlacement` | STUB-SUCCEED |  |  |
| `IsIconic` | REUSE | user32.c |  |
| `DrawMenuBar` | STUB-SUCCEED |  |  |
| `GetSystemMenu` | STUB-SUCCEED |  |  |
| `CheckMenuItem` | STUB-SUCCEED |  |  |
| `InsertMenuItemW` | STUB-SUCCEED |  |  |
| `InvalidateRect` | STUB-SUCCEED |  |  |
| `GetRawInputData` | NEW-REAL |  |  |
| `ActivateKeyboardLayout` | STUB-SUCCEED |  |  |
| `GetKeyboardLayoutNameW` | NEW-REAL |  | "00000409" |
| `GetKeyboardLayout` | REUSE | user32.c |  |
| `GetKeyNameTextW` | NEW-REAL |  | key names for prompts |
| `MapVirtualKeyW` | NEW-REAL |  |  |
| `SetCursorPos` | REUSE | user32.c |  |
| `SetPhysicalCursorPos` | STUB-SUCCEED |  |  |
| `GetPhysicalCursorPos` | STUB-SUCCEED |  |  |
| `LogicalToPhysicalPoint` | STUB-SUCCEED |  |  |
| `PhysicalToLogicalPoint` | STUB-SUCCEED |  |  |
| `GetRawInputDeviceInfoW` | NEW-REAL |  |  |
| `RegisterRawInputDevices` | NEW-REAL |  | TRUE; keys arrive as WM_INPUT later |
| `GetRawInputDeviceList` | STUB-FAIL |  | 0 devices at boot |
| `WaitMessage` | NEW-REAL |  |  |
| `UnregisterClassW` | STUB-SUCCEED |  |  |
| `GetActiveWindow` | REUSE | user32.c |  |
| `SendInput` | STUB-FAIL |  | 0 |
| `DrawTextW` | STUB-SUCCEED |  |  |
| `UpdateWindow` | REUSE | user32.c |  |
| `SetActiveWindow` | STUB-SUCCEED |  |  |
| `GetDC` | REUSE | user32.c |  |
| `ReleaseDC` | REUSE | user32.c |  |
| `BeginPaint` | REUSE | user32.c |  |
| `EndPaint` | REUSE | user32.c |  |
| `GetUpdateRect` | STUB-SUCCEED |  |  |
| `EnumDisplaySettingsW` | NEW-REAL |  | modes from the render resolution |
| `EnumDisplayDevicesW` | NEW-REAL |  | one display |
| `DisplayConfigGetDeviceInfo` | STUB-FAIL |  | ERROR_NOT_SUPPORTED (HDR off) |
| `RegisterWindowMessageW` | NEW-REAL |  |  |
| `LoadBitmapW` | STUB-SUCCEED |  |  |
| `LoadIconW` | STUB-SUCCEED |  |  |
| `LoadImageW` | STUB-SUCCEED |  |  |
| `CheckDlgButton` | STUB-SUCCEED |  |  |
| `IsDlgButtonChecked` | STUB-SUCCEED |  |  |
| `SendDlgItemMessageW` | STUB-SUCCEED |  |  |
| `EnableWindow` | STUB-SUCCEED |  |  |
| `SetPropA` | STUB-SUCCEED |  |  |
| `GetPropA` | STUB-SUCCEED |  |  |
| `GetWindowLongW` | NEW-REAL |  |  |
| `GetWindowTextA` | STUB-SUCCEED |  |  |
| `EnumChildWindows` | STUB-SUCCEED |  |  |
| `EnumWindows` | STUB-SUCCEED |  |  |
| `RealGetWindowClassA` | STUB-SUCCEED |  |  |
| `GetLastInputInfo` | STUB-SUCCEED |  |  |
| `RegisterDeviceNotificationW` | STUB-SUCCEED |  | dummy handle |
| `SetWindowPos` | REUSE | user32.c |  |
| `CallWindowProcW` | NEW-REAL |  |  |
| `MonitorFromPoint` | NEW-REAL |  |  |
| `ShowWindow` | REUSE | user32.c |  |
| `SystemParametersInfoW` | NEW-REAL |  | work area = screen |
| `MessageBoxA` | REUSE | user32.c |  |
| `SetWindowTextW` | STUB-SUCCEED |  |  |
| `UnregisterDeviceNotification` | STUB-SUCCEED |  | TRUE |

### GDI32.dll (15: REUSE 12, STUB-SUCCEED 3)

| Function | Class | 32-bit file | Notes |
|---|---|---|---|
| `DeleteObject` | REUSE | user32.c |  |
| `GetDeviceCaps` | REUSE | user32.c |  |
| `GetTextExtentPointW` | STUB-SUCCEED |  |  |
| `SelectObject` | REUSE | user32.c |  |
| `SetBkMode` | REUSE | user32.c |  |
| `StretchBlt` | REUSE | user32.c |  |
| `SetStretchBltMode` | REUSE | user32.c |  |
| `SetTextColor` | REUSE | user32.c |  |
| `GetObjectW` | REUSE | user32.c |  |
| `CreateFontW` | STUB-SUCCEED |  |  |
| `CreateCompatibleDC` | REUSE | user32.c |  |
| `CreateCompatibleBitmap` | REUSE | user32.c |  |
| `BitBlt` | STUB-SUCCEED |  |  |
| `GetStockObject` | REUSE | skyrim_shims.c |  |
| `DeleteDC` | REUSE | user32.c |  |

### ADVAPI32.dll (16: NEW-REAL 4, REUSE 6, STUB-FAIL 3, STUB-SUCCEED 3)

| Function | Class | 32-bit file | Notes |
|---|---|---|---|
| `RegOpenKeyExW` | NEW-REAL |  | registry emulation: <save>/registry.txt; HKLM\\...\\CurrentVersion (10/0/19045), HKCU\\Software\\Insomniac Games\\Marvel's Spider-Man Remastered (low defaults) |
| `LookupPrivilegeValueW` | STUB-FAIL |  | FALSE |
| `AdjustTokenPrivileges` | STUB-FAIL |  | FALSE |
| `OpenProcessToken` | STUB-FAIL |  | FALSE (no SeLockMemoryPrivilege) |
| `RegSetValueExA` | REUSE | misc.c |  |
| `RegQueryValueExA` | REUSE | misc.c |  |
| `RegOpenKeyExA` | REUSE | misc.c |  |
| `RegCreateKeyExA` | REUSE | skyrim_shims.c |  |
| `EventWriteTransfer` | STUB-SUCCEED |  |  |
| `EventUnregister` | STUB-SUCCEED |  |  |
| `EventRegister` | STUB-SUCCEED |  | ERROR_SUCCESS, handle 0 (ETW off) |
| `RegCloseKey` | REUSE | misc.c |  |
| `GetUserNameA` | NEW-REAL |  | "Player" |
| `GetUserNameW` | NEW-REAL |  | "Player" |
| `RegGetValueA` | REUSE | obse.c |  |
| `RegQueryValueExW` | NEW-REAL |  |  |

### SHELL32.dll (4: NEW-REAL 2, STUB-FAIL 2)

| Function | Class | 32-bit file | Notes |
|---|---|---|---|
| `ShellExecuteExW` | STUB-FAIL |  | FALSE |
| `ShellExecuteW` | STUB-FAIL |  | (HINSTANCE)2 = failure |
| `SHGetFolderPathW` | NEW-REAL |  | NEW-REAL: CSIDL_PERSONAL/LOCAL_APPDATA -> <save>/Documents etc. |
| `SHCreateDirectoryExW` | NEW-REAL |  | NEW-REAL: mkdir -p |

### ole32.dll (12: NEW-REAL 2, REUSE 7, STUB-SUCCEED 3)

| Function | Class | 32-bit file | Notes |
|---|---|---|---|
| `CoTaskMemFree` | REUSE | skyrim_shims.c |  |
| `CoCreateGuid` | NEW-REAL |  | random v4 |
| `CoInitializeEx` | REUSE | misc.c |  |
| `RevokeDragDrop` | STUB-SUCCEED |  | S_OK |
| `ReleaseStgMedium` | STUB-SUCCEED |  |  |
| `RegisterDragDrop` | STUB-SUCCEED |  | S_OK |
| `PropVariantClear` | REUSE | misc.c |  |
| `CoCreateInstance` | REUSE | misc.c |  |
| `CLSIDFromString` | REUSE | misc.c |  |
| `StringFromCLSID` | NEW-REAL |  |  |
| `CoSetProxyBlanket` | REUSE | misc.c |  |
| `CoUninitialize` | REUSE | misc.c |  |

### OLEAUT32.dll (3: NEW-REAL 1, REUSE 2)

| Function | Class | 32-bit file | Notes |
|---|---|---|---|
| `SysAllocString` | REUSE | misc.c |  |
| `SysFreeString` | REUSE | misc.c |  |
| `VariantClear` | NEW-REAL |  |  |

### UxTheme.dll (1: STUB-SUCCEED 1)

| Function | Class | 32-bit file | Notes |
|---|---|---|---|
| `EnableThemeDialogTexture` | STUB-SUCCEED |  | S_OK |

### delay-load: amd_fidelityfx_dx12.dll (5: STUB-FAIL 5)

| Function | Class | 32-bit file | Notes |
|---|---|---|---|
| `ffxDispatch` | STUB-FAIL |  |  |
| `ffxDestroyContext` | STUB-FAIL |  |  |
| `ffxConfigure` | STUB-FAIL |  |  |
| `ffxQuery` | STUB-FAIL |  |  |
| `ffxCreateContext` | STUB-FAIL |  | FFX_API_RETURN_ERROR (1) |

### delay-load: sl.interposer.dll (12: STUB-FAIL 12)

| Function | Class | 32-bit file | Notes |
|---|---|---|---|
| `slGetFeatureFunction` | STUB-FAIL |  |  |
| `slGetNewFrameToken` | STUB-FAIL |  |  |
| `slEvaluateFeature` | STUB-FAIL |  |  |
| `slSetFeatureLoaded` | STUB-FAIL |  |  |
| `slIsFeatureSupported` | STUB-FAIL |  |  |
| `D3D12SerializeRootSignature` | STUB-FAIL |  |  |
| `slSetTag` | STUB-FAIL |  |  |
| `slSetD3DDevice` | STUB-FAIL |  |  |
| `slShutdown` | STUB-FAIL |  |  |
| `slInit` | STUB-FAIL |  | sl::Result non-zero: Streamline off (DX12-only anyway) |
| `slSetConstants` | STUB-FAIL |  |  |
| `slFreeResources` | STUB-FAIL |  |  |

### delay-load: libxess.dll (6: STUB-FAIL 6)

| Function | Class | 32-bit file | Notes |
|---|---|---|---|
| `xessD3D12Execute` | STUB-FAIL |  |  |
| `xessD3D12CreateContext` | STUB-FAIL |  | XESS_RESULT_ERROR_UNSUPPORTED_DEVICE (-1) |
| `xessSetVelocityScale` | STUB-FAIL |  |  |
| `xessDestroyContext` | STUB-FAIL |  |  |
| `xessD3D12Init` | STUB-FAIL |  |  |
| `xessGetInputResolution` | STUB-FAIL |  |  |

### delay-load: bink2w64.dll (22: STUB-FAIL 14, STUB-SUCCEED 8)

| Function | Class | 32-bit file | Notes |
|---|---|---|---|
| `BinkDoFrame` | STUB-FAIL |  |  |
| `BinkSetMemory` | STUB-SUCCEED |  |  |
| `BinkOpenXAudio2` | STUB-SUCCEED |  | returns open-fn ptr |
| `BinkSetSoundSystem` | STUB-SUCCEED |  | 1 |
| `BinkSetIO` | STUB-SUCCEED |  |  |
| `BinkSetSoundTrack` | STUB-SUCCEED |  |  |
| `BinkWaitStopAsyncThreadsMulti` | STUB-SUCCEED |  |  |
| `BinkRequestStopAsyncThreadsMulti` | STUB-SUCCEED |  |  |
| `BinkDoFrameAsyncWait` | STUB-FAIL |  |  |
| `BinkDoFrameAsyncMulti` | STUB-FAIL |  |  |
| `BinkStartAsyncThread` | STUB-FAIL |  |  |
| `BinkShouldSkip` | STUB-FAIL |  |  |
| `BinkSetSpeakerVolumes` | STUB-FAIL |  |  |
| `BinkPause` | STUB-FAIL |  |  |
| `BinkClose` | STUB-SUCCEED |  |  |
| `BinkWait` | STUB-FAIL |  |  |
| `BinkNextFrame` | STUB-FAIL |  |  |
| `BinkRegisterFrameBuffers` | STUB-FAIL |  |  |
| `BinkSetWillLoop` | STUB-FAIL |  |  |
| `BinkGetFrameBuffersInfo` | STUB-FAIL |  |  |
| `BinkGetError` | STUB-FAIL |  | "Bink disabled" |
| `BinkOpen` | STUB-FAIL |  | boot: NULL (video skipped); later: lift bink2w64.dll |
