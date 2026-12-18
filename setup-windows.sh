#!/usr/bin/env bash
set -euo pipefail

if [[ ${MSYSTEM:-} != UCRT64 ]]; then
    echo "Run this script in the MSYS2 UCRT64 shell." >&2
    exit 1
fi
cd "$(dirname "$0")"
build=build/windows
targets=(wemu appgui wemu_shader_lower)
case "${1:-}" in
    --test) targets+=(all) ;;
    "") ;;
    *) echo "Usage: bash setup-windows.sh [--test]" >&2; exit 2 ;;
esac

pacman -S --needed --noconfirm \
    mingw-w64-ucrt-x86_64-{gcc,cmake,ninja,pkgconf,glm,zlib,gtest,glslang} \
    mingw-w64-ucrt-x86_64-{vulkan-headers,vulkan-loader,SDL2,SDL2_image,ffmpeg} \
    mingw-w64-ucrt-x86_64-{qt6-declarative,qt6-tools,qt6-multimedia}

cmake -S . -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DWEMU_ENABLE_X64_JIT=ON
cmake --build "$build" --parallel "${JOBS:-6}" --target "${targets[@]}"
if [[ ${1:-} == --test ]]; then
    ctest --test-dir "$build" --output-on-failure
fi
