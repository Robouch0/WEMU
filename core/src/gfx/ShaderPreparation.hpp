/*
** EPITECH PROJECT, 2026
** core
** File description:
** ShaderPreparation -- compiles a game's shaders without running it
*/

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace Core::Gfx::ShaderPreparation {
    // Where a game stands. Compiled shaders only serve the same WEMU, system and graphics driver:
    // after an update of any of them, the recipes are still there but have to be compiled again.
    struct State {
            enum class Kind { Never, Partial, Ready, Outdated };
            Kind kind{Kind::Never};
            std::size_t known{}; // pipelines the recipes describe, or those of the last preparation
            std::size_t prepared{}, failed{}; // by the last preparation, failed ones not counted in prepared
            std::uint64_t recipeBytes{};
    };
    const char *name(State::Kind kind);

    // `executable` is the canonical path of the game's RPX, as given to recordRecipesOf().
    State stateOf(const std::string &executable);

    // Command line `wemu --prepare-shaders <rpx>`: compiles the pipelines sessions noted, then the
    // shaders found in the game's files (its content folder, over those of WEMU_CONTENT_LAYER). Writes "progress <done> <total>" lines, then
    // "result <prepared> <failed> <total> <seconds>". SIGTERM and SIGINT stop it cleanly: what is
    // compiled is kept and the next preparation goes through it quickly.
    int prepare(const std::string &executable);
    // Command line `wemu --shader-states <rpx>...`: one "<state> <known> <prepared> <failed> <bytes>" line each.
    int printStates(int count, const char *const *executables);
} // namespace Core::Gfx::ShaderPreparation
