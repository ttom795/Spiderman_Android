# Host (x86-64 Linux) build of the port's dxvk-native, for testing the D3D11/DXGI
# bridge (runtime/win64/d3d11_bridge.c) against a real dxvk on lavapipe.
# Same sources and options as the Android build (android/app/jni/dxvk).
#   cmake -S tools/dxvkhost -B /home/claude/work/dxvkhost -G Ninja -DCMAKE_BUILD_TYPE=Release
#   ninja -C /home/claude/work/dxvkhost -j2
# Needs libsdl2-dev, libvulkan-dev and a Vulkan driver (mesa-vulkan-drivers: lavapipe).
cmake_minimum_required(VERSION 3.16)
project(dxvkhost C CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
find_package(SDL2 REQUIRED)
add_library(SDL2 INTERFACE)                    # the dxvk CMake file links "SDL2"
target_link_libraries(SDL2 INTERFACE SDL2::SDL2)
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../../android/app/jni/dxvk dxvk)
