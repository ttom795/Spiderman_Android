# FAudio (upstream github.com/FNA-XNA/FAudio, commit in UPSTREAM), built as a
# static library with its SDL2 platform layer: the XAudio2 implementation behind
# runtime/win64/xaudio2.c. Only the sources the runtime needs; no FFmpeg/WMA,
# no GStreamer. Hook-up (in jni/CMakeLists.txt, owned elsewhere):
#   add_subdirectory(FAudio)            after add_subdirectory(SDL2)
#   target_link_libraries(main PRIVATE FAudio)
cmake_minimum_required(VERSION 3.10)
project(FAudio C)

add_library(FAudio STATIC
    src/FAudio.c
    src/FAudio_internal.c
    src/FAudio_internal_simd.c
    src/FAudio_operationset.c
    src/FAudio_platform_sdl2.c
    src/FAudioFX_collector.c
    src/FAudioFX_reverb.c
    src/FAudioFX_volumemeter.c
    src/FAPOBase.c
    src/FAPOFX.c
    src/FAPOFX_echo.c
    src/FAPOFX_eq.c
    src/FAPOFX_masteringlimiter.c
    src/FAPOFX_reverb.c
    src/F3DAudio.c)
target_include_directories(FAudio PUBLIC include)
target_compile_definitions(FAudio PRIVATE FAUDIO_SDL2_PLATFORM)
set_target_properties(FAudio PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_compile_options(FAudio PRIVATE -O2 -Wno-unused-function -Wno-unused-variable)
target_link_libraries(FAudio PRIVATE SDL2)
