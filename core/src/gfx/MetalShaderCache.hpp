/*
** EPITECH PROJECT, 2026
** core
** File description:
** MetalShaderCache -- gives each game its own store of the shaders macOS compiled
*/

#pragma once

#include <string>

namespace Core::Gfx::MetalShaderCache {
    // Metal keeps what it compiles in files of about 1 GB shared by every program without a bundle,
    // and drops the oldest shaders beyond. Two games prepared whole overflow them. From this call on,
    // this process uses a folder of its own instead, `metal-*` in the shader cache directory, named
    // after the canonical path of the game's executable. Call it before anything creates a device.
    //
    // Returns false when that folder starts empty: the first time, and after an update of macOS,
    // which compiles everything again.
    bool select(const std::string &executable);
    // The folder of the game, empty when the shared files are used.
    const std::string &directory();
} // namespace Core::Gfx::MetalShaderCache
