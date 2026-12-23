#!/bin/sh
# Host check (no Android build): translate DXBC blobs with the dxvk this port
# ships (android/app/jni/dxvk, its own DXBC -> SPIR-V compiler) and validate
# the SPIR-V with spirv-val for Vulkan 1.1.
# usage: tools/dll64/dxvk_check/run.sh blob.dxbc [blob.dxbc ...]
# Needs clang++ and spirv-val (SPIRV-Tools).
set -e
HERE=$(cd "$(dirname "$0")" && pwd); ROOT=$(cd "$HERE/../../.." && pwd)
D=$ROOT/android/app/jni/dxvk
OUT=${DXBC_CHECK_DIR:-/tmp/dxbc_check}; mkdir -p "$OUT"
if [ ! -x "$OUT/dxbc_check" ]; then
  SRCS="$(ls $D/src/dxbc/*.cpp | grep -v dxbc_options.cpp) $D/src/spirv/spirv_module.cpp $D/src/spirv/spirv_code_buffer.cpp \
        $D/src/spirv/spirv_compression.cpp $D/src/util/log/log.cpp $HERE/check.cpp $HERE/fake_shader.cpp"
  INC="-I$D/src/dxbc -I$D/src/dxvk -I$D/src -I$D/include -I$D/include/native -I$D/include/native/directx \
       -I$D/include/native/windows -I$D/include/vulkan/include -I$D/include/spirv/include"
  clang++ -std=c++17 -O1 -w -DDXVK_NATIVE $INC $SRCS -lpthread -o "$OUT/dxbc_check"
fi
bad=0
for f in "$@"; do
  n=$(basename "$f" .dxbc)
  if "$OUT/dxbc_check" "$f" "$OUT/$n.spv" && spirv-val --target-env vulkan1.1 "$OUT/$n.spv"; then echo "  $n: valid SPIR-V"
  else echo "  $n: FAILED"; bad=$((bad + 1)); fi
done
exit $bad
