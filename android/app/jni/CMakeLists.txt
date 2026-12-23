cmake_minimum_required(VERSION 3.18)
project(spiderman C CXX)
set(CMAKE_CXX_STANDARD 17)
# Spider-Man port: arm64-v8a only (build.gradle abiFilters); the recompiled code is 64-bit.
if(ANDROID AND NOT ANDROID_ABI STREQUAL "arm64-v8a")
  message(FATAL_ERROR "Spider-Man port builds for arm64-v8a only (got ${ANDROID_ABI})")
endif()
# Each recompiled file needs 1-2 GB of RAM to compile; cap parallel jobs.
set(LB_GEN_JOBS 2 CACHE STRING "parallel compiles of recompiled code")
set_property(GLOBAL APPEND PROPERTY JOB_POOLS gen=${LB_GEN_JOBS})

set(SDL_SHARED ON CACHE BOOL "" FORCE)
set(SDL_STATIC OFF CACHE BOOL "" FORCE)
set(SDL_TEST OFF CACHE BOOL "" FORCE)
add_subdirectory(SDL2)
add_subdirectory(adrenotools)
# Graphics: dxvk-native 1.9.2b, D3D11 + DXGI (libdxvk_d3d11.so), plus the
# adrenotools driver loader for the GPU driver zip in the game folder.
add_subdirectory(dxvk)
# Audio: FAudio (XAudio2 2.9 for the game's Wwise), static, SDL2 output.
add_subdirectory(FAudio)
add_subdirectory(game)
