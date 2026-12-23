# DLLs the game loads: D3DCompiler_47 and bink2w64

## D3DCompiler_47.dll: baked blobs (done)

The game's D3D11 driver won't start unless `D3DCompiler_47.dll` loads and
`D3DCompile` works (exe `0x141cbd1ac`). The game only ever compiles six
shaders, all from one built-in HLSL string (`0x144f369a0`, 0x594 bytes):

| Entry | Target | DXBC bytes |
|---|---|---|
| QuadVertexShader | vs_4_0 | 580 |
| QuadPixelShaderColor | ps_4_0 | 604 |
| QuadPixelShaderBorder | ps_4_0 | 808 |
| QuadPixelShaderTexture | ps_4_0 | 600 |
| QuadPixelShaderGamma | ps_4_0 | 872 |
| QuadPixelShaderGammaHDR | ps_4_0 | 872 |

They have no source name, defines or include handler, and flags are 0/0. "vs_4_0" and "ps_4_0" appear
nowhere else in the exe; the material shaders ship precompiled in the data.

**Route:** compile those six once with the user's own `d3dcompiler_47.dll` and
build the bytes into the runtime. `runtime/win64/d3dcompile.c` serves them,
matched on a hash of the source text, the entry point, the target and the
flags. Any other request fails with `E_FAIL`, an error blob naming it, and a
log line. Without the generated file every call fails the same way, so a
build without it still links. Converting the whole 4 MB compiler was the
alternative; it isn't needed for these six.

- `bake_quad.sh EXE DLL`: pulls the HLSL out of the exe (`extract_quad_src.py`),
  runs `d3dc_bake.exe` (MinGW, `d3dc_bake.c`) under Wine with the user's DLL,
  and writes `gen64/d3dc_quad_blobs.c` (`dxbc2c.py` checks each blob's DXBC
  header and that it has a code chunk). Needs mingw-w64, wine64, python3 and
  pefile. `gen64/` is generated from the user's game files: never commit it.
- `dxvk_check/run.sh BLOB...`: host check. It builds the DXBC to SPIR-V
  translator from the dxvk this port ships, with `fake_shader.cpp` standing in
  for the dxvk core, translates each blob and runs `spirv-val` for Vulkan 1.1.
- `runtime/win64/test/d3dcompile_test.c`: the shim with the game's exact
  arguments; the bytes match the baked files; unknown entry, changed source
  and nonzero flags all fail cleanly.

**Results (2026-12-10):**
- All six compile with the user's DLL.
- The shim test passes, and fails cleanly without the generated file.
- dxvk translates all six to SPIR-V that passes `spirv-val` (vulkan1.1).

**Cost later:** none, unless a game patch changes the HLSL. The hash then
misses, the log names the shader, and `bake_quad.sh` is run again.

## bink2w64.dll: videos skipped for the first boot, then convert the DLL

The game delay-loads 22 Bink functions. For the first boot, `runtime/win64/stub_bink.c`
makes `BinkOpen` return NULL, so every video (intro logos, cutscenes) is
skipped. The setup calls (`BinkSetMemory`, `BinkSetIO`, `BinkSetSoundSystem`,
`BinkSetSoundTrack`) succeed so the movie system initialises.

The exe handles NULL at all three `BinkOpen` call sites:
- `0x1417a4f58`: tests the handle; NULL calls `BinkGetError` and takes the
  failure branch (`0x1417a54e8`).
- `0x142100858`: tests the stored handle and skips (`je 0x1421008b6`).
- `0x1421006af`: stores the handle for its caller, which tests it.

**Later: convert the DLL.** `bink2w64.dll` is small: 391 KB, 748 `.pdata`
entries, 76 exports, image base `0x180000000` with relocations. Its 108 imports
are almost all in the kernel32 set the runtime already needs (threads,
semaphores, mutexes, files, time), plus:
- **Unwind and exceptions** (RtlUnwindEx, RtlVirtualUnwind,
  RtlLookupFunctionEntry, RtlCaptureContext, AddVectoredExceptionHandler).
  This is the same support the exe needs (tools/lift64 exceptions work).
- **ole32 CoCreateInstance for XAudio2.** The game hands Bink its sound system
  through `BinkOpenXAudio2`, so Bink audio comes through the port's XAudio2
  layer once that exists.
- **WINMM waveOut*:** not used by this game's sound path; it can stay stubbed.
- **GetWindowsDirectoryA/GetSystemDirectoryA:** trivial.

Steps, after the exe boots:
1. Convert it with tools/lift64. It needs a DLL mode: load at its own base,
   apply relocations, and add exports to the shim table under "bink2w64.dll".
2. Replace `stub_bink.c` with the converted exports.
3. Frames reach the game through `BinkRegisterFrameBuffers` /
   `BinkGetFrameBuffersInfo`. The game uploads the YUV planes to its own D3D11
   textures, so nothing extra is needed on the graphics side.
4. Check on the phone: decode speed on low-end cores. Bink 2 is SIMD-heavy
   (SSE in the PC DLL), and the converter maps that to NEON.
