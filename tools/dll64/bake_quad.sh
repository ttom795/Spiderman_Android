#!/bin/sh
# Bake the game's six start-up shaders (D3DCompile at NxD3D11Driver init) into
# gen64/d3dc_quad_blobs.c, using the user's own Spider-Man.exe (the HLSL source)
# and d3dcompiler_47.dll (run under Wine on an x86-64 Linux PC).
# Needs: python3 + pefile, x86_64-w64-mingw32-gcc, wine64.
# usage: tools/dll64/bake_quad.sh /path/to/Spider-Man.exe /path/to/d3dcompiler_47.dll
set -e
EXE=$1; DLL=$2
HERE=$(cd "$(dirname "$0")" && pwd); ROOT=$(cd "$HERE/../.." && pwd)
WORK=$(mktemp -d); trap 'rm -rf "$WORK"' EXIT
python3 -I "$HERE/extract_quad_src.py" "$EXE" "$WORK/quad.hlsl"
cp "$DLL" "$WORK/d3dcompiler_47.dll"
x86_64-w64-mingw32-gcc -O2 -o "$WORK/d3dc_bake.exe" "$HERE/d3dc_bake.c"
mkdir -p "$WORK/out" "$ROOT/gen64"
WINE=$(command -v wine64 || echo /usr/lib/wine/wine64)
# a clean environment: some session variables make Wine 9 abort at start-up
(cd "$WORK" && env -i HOME="$HOME" PATH=/usr/bin:/bin WINEPREFIX="${WINEPREFIX:-$HOME/.wine-d3dc}" WINEDEBUG=-all \
    "$WINE" d3dc_bake.exe d3dcompiler_47.dll quad.hlsl out)
python3 -I "$HERE/dxbc2c.py" "$WORK/quad.hlsl" "$WORK/out" "$ROOT/gen64/d3dc_quad_blobs.c"
echo "wrote gen64/d3dc_quad_blobs.c"
