# comgen: D3D11/DXGI COM bridge generator

`comgen.py` reads the C vtable structs and `MIDL_INTERFACE` lines in dxvk-native's
`include/native/directx/{d3d11,d3d11_1..4,dxgi,dxgi1_2..6}.h` and writes:

- `runtime/win64/d3d11_thunks.c`: one thunk per distinct method (528), the
  interface table (110 interfaces with GUID, parent and vtable length: 2,590
  slots) and the registration table for the pseudo-module `d3d11_vt`.
- `runtime/win64/d3d11_ifaces.h`: `BRI_<Interface>` indices.

    python3 -I tools/comgen/comgen.py android/app/jni/dxvk/include/native/directx \
        runtime/win64/d3d11_thunks.c runtime/win64/d3d11_ifaces.h

It prints any parameter it can't classify; the current headers give none.
Methods that need hand-written translation are listed in `OVERRIDES` and live in
`runtime/win64/d3d11_bridge.c` (design notes at the top of that file).

## Why plain pass-through is safe for structs

The dxvk-native headers' structs match Windows x64 exactly, except where text is
stored as `WCHAR` (4 bytes on Linux/Android, 2 on Windows). Checked by dumping
clang record layouts for every D3D11/DXGI struct for both targets:

    clang --target=x86_64-linux-gnu        -fsyntax-only -Xclang -fdump-record-layouts-simple ...
    clang --target=x86_64-pc-windows-msvc  -fsyntax-only -Xclang -fdump-record-layouts-simple ...

220 records compared: 214 identical; the 6 that differ are DXGI_ADAPTER_DESC,
DXGI_ADAPTER_DESC1/2/3, DXGI_OUTPUT_DESC and DXGI_OUTPUT_DESC1, which the bridge
translates (GetDesc overrides).
