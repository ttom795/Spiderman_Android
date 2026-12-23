#!/bin/sh
# Host test of the D3D11/DXGI bridge against a real dxvk-native on lavapipe.
# Needs: the host dxvk build (tools/dxvkhost/CMakeLists.txt; default build dir
# below), libsdl2-dev, mesa-vulkan-drivers (lavapipe) and xvfb.
#   sh runtime/win64/test/d3d11_test.sh [DXVK_HOST_BUILD_DIR]
set -e
D=$(cd "$(dirname "$0")/.." && pwd)
ROOT=$(cd "$D/../.." && pwd)
B=${1:-/home/claude/work/dxvkhost}
INC=$ROOT/android/app/jni/dxvk/include/native
OUT=${TMPDIR:-/tmp}/d3d11_test
python3 -I "$ROOT/tools/comgen/comgen.py" "$INC/directx" "$D/d3d11_thunks.c" "$D/d3d11_ifaces.h" >/dev/null
${CC:-clang} -std=gnu11 -O1 -g -Wall -Wno-unused-function -isystem "$INC" -isystem "$INC/windows" -isystem "$INC/directx" \
    -o "$OUT" "$D/test/d3d11_test.c" "$D/d3d11_bridge.c" "$D/d3d11_thunks.c" \
    "$B/dxvk/libdxvk_d3d11.so" -Wl,-rpath,"$B/dxvk" $(sdl2-config --cflags --libs) -lpthread -lm
ICD=$(ls /usr/share/vulkan/icd.d/lvp_icd*.json | head -1)
cd "${TMPDIR:-/tmp}"
VK_ICD_FILENAMES=$ICD DXVK_LOG_LEVEL=${DXVK_LOG_LEVEL:-warn} xvfb-run -a -s "-screen 0 640x480x24" "$OUT"
