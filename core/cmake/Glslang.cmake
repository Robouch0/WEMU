# GLSL to SPIR-V inside the emulator: glslangValidator spends ~90 ms building its built-in symbol
# tables on every launch, which froze the game for each shader first seen during play.
include(FetchContent)
set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
set(BUILD_EXTERNAL OFF)
set(GLSLANG_TESTS OFF)
set(GLSLANG_ENABLE_INSTALL OFF)
set(ENABLE_GLSLANG_BINARIES OFF)
set(ENABLE_HLSL OFF)
set(ENABLE_OPT OFF)
FetchContent_Declare(wemu_glslang
    URL https://github.com/KhronosGroup/glslang/archive/refs/tags/16.2.0.tar.gz
    URL_HASH SHA256=01985335785c97906a91afe3cb5ee015997696181ec6c125bab5555602ba08e2
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)
FetchContent_MakeAvailable(wemu_glslang)
