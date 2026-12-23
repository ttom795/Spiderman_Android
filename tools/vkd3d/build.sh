#!/bin/sh
# Builds vkd3d-proton (D3D12 on Vulkan) for the port: arm64 Android libraries for the APK
# (android/app/vkd3d-libs/arm64-v8a, git-ignored) and an x86-64 build for host test runs.
#   tools/vkd3d/build.sh [WORK_DIR]
# Needs meson, ninja, glslang and widl (wine64-tools). VKD3D_PORT turns on the port's patches
# (Win32 event handles through the port's kernel32, the port's Vulkan loader, Android surface).
set -e
HERE=$(cd "$(dirname "$0")" && pwd); PORT=$(cd "$HERE/../.." && pwd)
WORK=${1:-$PORT/../vkd3d-build}; TAG=v3.2
NDK=${ANDROID_NDK:-/opt/android-sdk/ndk/26.3.11579264}/toolchains/llvm/prebuilt/linux-x86_64
if [ ! -d "$WORK/src" ]; then
  git clone -q --depth 1 --branch $TAG --recurse-submodules --shallow-submodules \
      https://github.com/HansKristian-Work/vkd3d-proton.git "$WORK/src"
  (cd "$WORK/src" && git apply "$HERE/vkd3d-proton-port.patch")
fi
cat > "$WORK/android.txt" <<CROSS
[binaries]
c = '$NDK/bin/aarch64-linux-android28-clang'
cpp = '$NDK/bin/aarch64-linux-android28-clang++'
ar = '$NDK/bin/llvm-ar'
strip = '$NDK/bin/llvm-strip'
[host_machine]
system = 'android'
cpu_family = 'aarch64'
cpu = 'armv8'
endian = 'little'
[built-in options]
c_args = ['-moutline-atomics', '-DVKD3D_PORT']
cpp_args = ['-moutline-atomics']
cpp_link_args = ['-static-libstdc++']
CROSS
printf "[built-in options]\nc_args = ['-DVKD3D_PORT']\n" > "$WORK/host.txt"
OPTS="--buildtype release -Denable_tests=false -Denable_extras=false -Denable_trace=false"
cd "$WORK/src"
[ -d build-android ] || meson setup build-android --cross-file "$WORK/android.txt" $OPTS
[ -d build-host ] || meson setup build-host --native-file "$WORK/host.txt" $OPTS
ninja -C build-android -j2
ninja -C build-host -j2
OUT=$PORT/android/app/vkd3d-libs/arm64-v8a; mkdir -p "$OUT"
for l in d3d12 d3d12core; do
  "$NDK/bin/llvm-strip" -o "$OUT/libvkd3d-proton-$l.so" build-android/libs/$l/libvkd3d-proton-$l.so
done
echo "vkd3d-proton $TAG: $OUT, host build in $WORK/src/build-host"
