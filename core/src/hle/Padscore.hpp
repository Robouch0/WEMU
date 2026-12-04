/*
** EPITECH PROJECT, 2026
** core
** File description:
** Padscore -- HLE for padscore.rpl (WPAD/KPAD), the Wii U controllers beyond the GamePad. Every
** extra host controller is presented as a Wii U Pro Controller on WPAD channels 0..3, which is
** how titles see the second to fifth local players.
*/

#pragma once

#include <array>
#include <cstdint>

namespace Core {
    class Interpreter;
} // namespace Core

namespace Core::Padscore {
    // VPAD button bits (the host's controller vocabulary) to WPAD_PRO_* bits, including the
    // stick-emulation directions a real Pro Controller adds at half tilt.
    std::uint32_t proButtons(std::uint32_t vpad, const std::array<float, 2> &leftStick, const std::array<float, 2> &rightStick);
    // Reports controllers connecting or leaving to the title's callbacks and runs its sampling
    // callbacks. Called once per GamePad read: titles that only wait for connect callbacks never
    // poll padscore themselves.
    void refresh(Core::Interpreter &cpu);
} // namespace Core::Padscore

void RegisterPadscoreFunctions();
