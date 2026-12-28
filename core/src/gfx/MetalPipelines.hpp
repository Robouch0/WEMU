/*
** EPITECH PROJECT, 2026
** core
** File description:
** MetalPipelines -- compiles a pair of shaders once for every state it is drawn with
*/

#pragma once

#include <cstdlib>
#include <string>

namespace Core::Gfx::MetalPipelines {
    inline bool requested()
    {
        const char *setting = std::getenv("WEMU_METAL4_PIPELINES");
        return setting && *setting == '1';
    }
    // MoltenVK asks Metal for a new pipeline for each state a pair of shaders is drawn with: blending,
    // format and mask of the color targets. Metal 4 (macOS 26) compiles the pair once without them,
    // then gives the pipeline of a state in a millisecond or two. When WEMU_METAL4_PIPELINES=1, the
    // pipelines MoltenVK creates from this call on go through it: all of them in a `preparing`
    // process, which notes their pairs in `directory`, and those of the noted pairs in a game.
    // The others are compiled as usual. Call it before anything creates a device.
    void enable(const std::string &directory, bool preparing);
    // Whether preparing a pipeline prepares its pair of shaders for every state.
#ifdef __APPLE__
    bool enabled();
#else
    inline bool enabled() { return false; }
#endif
} // namespace Core::Gfx::MetalPipelines
