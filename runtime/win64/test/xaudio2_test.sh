#!/bin/sh
# Build and run the XAudio2 host test: FAudio + xaudio2.c + a host SDL2 with
# only audio (dummy and disk drivers). SDL2 is built once into $SDLB.
set -e
ROOT=$(cd "$(dirname "$0")/../../.." && pwd)
SDL=$ROOT/android/app/jni/SDL2
FA=$ROOT/android/app/jni/FAudio
SDLB=${SDLB:-/tmp/sdlhost}
OUT=${OUT:-/tmp/xaudio2_test}
if [ ! -f "$SDLB/libSDL2.a" ]; then
  cmake -S "$SDL" -B "$SDLB" -DCMAKE_BUILD_TYPE=Release -DSDL_SHARED=OFF -DSDL_STATIC=ON -DSDL_TEST=OFF \
    -DSDL_VIDEO=OFF -DSDL_RENDER=OFF -DSDL_JOYSTICK=OFF -DSDL_HAPTIC=OFF -DSDL_SENSOR=OFF -DSDL_HIDAPI=OFF \
    -DSDL_POWER=OFF -DSDL_ALSA=OFF -DSDL_PULSEAUDIO=OFF -DSDL_PIPEWIRE=OFF -DSDL_JACK=OFF -DSDL_SNDIO=OFF \
    -DSDL_OSS=OFF -DSDL_DISKAUDIO=ON -DSDL_DUMMYAUDIO=ON -DSDL_X11=OFF -DSDL_WAYLAND=OFF -DSDL_KMSDRM=OFF \
    -DSDL_OPENGL=OFF -DSDL_OPENGLES=OFF -DSDL_VULKAN=OFF -DSDL_LIBUDEV=OFF -DSDL_DBUS=OFF -DSDL_IBUS=OFF >/dev/null
  make -C "$SDLB" -j2 >/dev/null
fi
CC=${CC:-clang}
$CC -O1 -g -Wall -Wextra -Wno-unused-parameter ${SAN:-} \
  -I"$ROOT/runtime/win64" -I"$FA/include" -I"$SDL/include" -I"$SDLB/include-config-release/SDL2" -DFAUDIO_SDL2_PLATFORM \
  "$ROOT/runtime/win64/test/xaudio2_test.c" "$ROOT/runtime/win64/xaudio2.c" "$FA"/src/*.c \
  "$SDLB/libSDL2.a" -lm -ldl -lpthread -o "$OUT"
"$OUT"
