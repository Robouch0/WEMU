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
    // pipelines MoltenVK creates from this call on go through it: in a `preparing` process, which
    // keeps their pairs in `directory`, and in a game prepared this way. Elsewhere they are compiled
    // as usual. Call it before anything creates a device.
    void enable(const std::string &directory, bool preparing);
    // Whether preparing a pipeline prepares its pair of shaders for every state.
#ifdef __APPLE__
    bool enabled();
    // The preparing process compiles nothing more: writes the pairs not written yet.
    void finish();
#else
    inline bool enabled() { return false; }
    inline void finish() {}
#endif
} // namespace Core::Gfx::MetalPipelines
