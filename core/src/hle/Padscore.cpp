/*
** EPITECH PROJECT, 2026
** core
** File description:
** Padscore -- see header. Layouts follow wut's padscore/kpad.h (KPADStatus is 0xF0 bytes, the
** Pro Controller block starts at 0x60). Connect callbacks run on the deferred callback pump.
*/

#include "Padscore.hpp"

#include <bit>
#include <cstddef>
#include <utility>

#include "cpu/interpreter/Interpreter.hpp"
#include "cpu/interpreter/SyscallHandler.hpp"
#include "cpu/memory/Memory.hpp"
#include "gfx/Renderer.hpp"
#include "hle/AsyncCallbacks.hpp"
#include "utils/DisplayTiming.hpp"

namespace {
    constexpr std::uint32_t kChannels = Core::Gfx::maxControllers;
    constexpr std::int32_t kWpadOk = 0, kWpadNoController = -1;
    constexpr std::int32_t kKpadOk = 0, kKpadInvalidController = -2;
    constexpr std::uint8_t kExtProController = 0x1F, kExtNotFound = 0xFD, kFormatProController = 0x16;
    constexpr std::uint32_t kStatusSize = 0xF0;

    struct Channel {
            std::uint32_t connectCallback{}, extensionCallback{}, samplingCallback{};
            std::uint64_t sampledAt{};
            // Last connection state the guest was told about through its callbacks.
            bool announced{};
            std::uint32_t previousHold{};
            Core::Gfx::ControllerState state;
    };
    std::array<Channel, kChannels> g_channels;

    // Tells the guest's callbacks that a controller connected or left: the connect callback with
    // the result, then the extension callback with the attached extension (as the system does).
    void announce(std::uint32_t index, bool connected)
    {
        auto &channel = g_channels[index];
        if (channel.announced == connected)
            return;
        channel.announced = connected;
        if (channel.connectCallback)
            Core::Async::enqueue(channel.connectCallback, index, std::uint32_t(connected ? kWpadOk : kWpadNoController));
        if (channel.extensionCallback)
            Core::Async::enqueue(channel.extensionCallback, index, connected ? kExtProController : kExtNotFound);
    }

    // Reads the next host sample and reports connection changes.
    Channel &sample(Core::Interpreter &cpu, std::uint32_t index)
    {
        auto &channel = g_channels[index];
        channel.state = cpu.m_renderer ? cpu.m_renderer->take_controller(index) : Core::Gfx::ControllerState{};
        if (!channel.state.connected)
            channel.previousHold = 0;
        announce(index, channel.state.connected);
        return channel;
    }

    void writeFloat(Core::Interpreter &cpu, std::uint32_t address, float value)
    {
        cpu.m_memory.write<std::uint32_t>(address, std::bit_cast<std::uint32_t>(value));
    }

    // KPADRead(chan, status*, count) and KPADReadEx(..., error*): one fresh sample, newest first.
    std::uint32_t readStatus(Core::Interpreter &cpu, std::uint32_t errorAddress)
    {
        const auto index = cpu.m_gpr[3], buffer = cpu.m_gpr[4], count = cpu.m_gpr[5];
        const auto fail = [&](std::int32_t error) {
            if (errorAddress)
                cpu.m_memory.write<std::uint32_t>(errorAddress, std::uint32_t(error));
            return 0u;
        };
        if (index >= kChannels)
            return fail(kKpadInvalidController);
        auto &channel = sample(cpu, index);
        if (!channel.state.connected)
            return fail(kKpadInvalidController);
        if (!buffer || !count)
            return fail(kKpadOk);
        const auto &state = channel.state;
        const auto hold = Core::Padscore::proButtons(state.buttons, state.leftStick, state.rightStick);
        for (std::uint32_t offset = 0; offset < kStatusSize; offset += 4)
            cpu.m_memory.write<std::uint32_t>(buffer + offset, 0);
        cpu.m_memory.write<std::uint8_t>(buffer + 0x5C, kExtProController);
        cpu.m_memory.write<std::uint8_t>(buffer + 0x5F, kFormatProController);
        cpu.m_memory.write<std::uint32_t>(buffer + 0x60, hold);
        cpu.m_memory.write<std::uint32_t>(buffer + 0x64, hold & ~channel.previousHold);
        cpu.m_memory.write<std::uint32_t>(buffer + 0x68, channel.previousHold & ~hold);
        writeFloat(cpu, buffer + 0x6C, state.leftStick[0]);
        writeFloat(cpu, buffer + 0x70, state.leftStick[1]);
        writeFloat(cpu, buffer + 0x74, state.rightStick[0]);
        writeFloat(cpu, buffer + 0x78, state.rightStick[1]);
        cpu.m_memory.write<std::uint32_t>(buffer + 0x80, 1); // wired: no battery to report
        channel.previousHold = hold;
        fail(kKpadOk);
        return 1;
    }

    void hle_KPADRead(Core::Interpreter &cpu) { cpu.m_gpr[3] = readStatus(cpu, 0); }
    void hle_KPADReadEx(Core::Interpreter &cpu) { cpu.m_gpr[3] = readStatus(cpu, cpu.m_gpr[6]); }

    // WPADProbe(chan, type*) -> WPADError.
    void hle_WPADProbe(Core::Interpreter &cpu)
    {
        const auto index = cpu.m_gpr[3], type = cpu.m_gpr[4];
        const bool connected = index < kChannels && sample(cpu, index).state.connected;
        if (type)
            cpu.m_memory.write<std::uint32_t>(type, connected ? kExtProController : kExtNotFound);
        cpu.m_gpr[3] = std::uint32_t(connected ? kWpadOk : kWpadNoController);
    }

    // KPADSetConnectCallback / WPADSetConnectCallback(chan, callback) -> previous callback. A
    // controller already connected is announced to the new callback.
    void hle_SetConnectCallback(Core::Interpreter &cpu)
    {
        const auto index = cpu.m_gpr[3];
        if (index >= kChannels) {
            cpu.m_gpr[3] = 0;
            return;
        }
        auto &channel = g_channels[index];
        channel.announced = false;
        cpu.m_gpr[3] = std::exchange(channel.connectCallback, cpu.m_gpr[4]);
    }

    // WPADSetExtensionCallback / KPADSetSamplingCallback / WPADSetSamplingCallback(chan, callback)
    // -> previous callback. The extension callback only reports later changes: titles set it
    // after probing, and calling it at once made them probe again in a loop.
    void hle_SetExtensionCallback(Core::Interpreter &cpu)
    {
        const auto index = cpu.m_gpr[3];
        cpu.m_gpr[3] = index < kChannels ? std::exchange(g_channels[index].extensionCallback, cpu.m_gpr[4]) : 0;
    }
    void hle_SetSamplingCallback(Core::Interpreter &cpu)
    {
        const auto index = cpu.m_gpr[3];
        cpu.m_gpr[3] = index < kChannels ? std::exchange(g_channels[index].samplingCallback, cpu.m_gpr[4]) : 0;
    }

    // WPADGetInfo(chan, info*) and WPADGetInfoAsync(chan, info*, callback) -> WPADError: a wired
    // Pro Controller with a full battery, its player LED lit.
    std::uint32_t writeInfo(Core::Interpreter &cpu)
    {
        const auto index = cpu.m_gpr[3], info = cpu.m_gpr[4];
        const bool connected = index < kChannels && cpu.m_renderer && cpu.m_renderer->controller_connected(index);
        if (connected && info) {
            for (std::uint32_t offset = 0; offset < 0x18; offset += 4)
                cpu.m_memory.write<std::uint32_t>(info + offset, 0);
            cpu.m_memory.write<std::uint32_t>(info + 0x08, 1); // extensionAttached
            cpu.m_memory.write<std::uint8_t>(info + 0x14, 4); // batteryLevel: full
            cpu.m_memory.write<std::uint8_t>(info + 0x15, std::uint8_t(1u << index)); // led
        }
        return std::uint32_t(connected ? kWpadOk : kWpadNoController);
    }
    void hle_WPADGetInfo(Core::Interpreter &cpu) { cpu.m_gpr[3] = writeInfo(cpu); }
    void hle_WPADGetInfoAsync(Core::Interpreter &cpu)
    {
        const auto index = cpu.m_gpr[3], callback = cpu.m_gpr[5];
        const auto result = writeInfo(cpu);
        if (callback)
            Core::Async::enqueue(callback, index, result);
        cpu.m_gpr[3] = result;
    }

    // WPADIsMplsAttached(chan, attached*, callback) -> WPADError. A Pro Controller has no MotionPlus.
    void hle_WPADIsMplsAttached(Core::Interpreter &cpu)
    {
        const auto index = cpu.m_gpr[3], attached = cpu.m_gpr[4], callback = cpu.m_gpr[5];
        const bool connected = index < kChannels && g_channels[index].state.connected;
        const auto result = std::uint32_t(connected ? kWpadOk : kWpadNoController);
        if (attached)
            cpu.m_memory.write<std::uint32_t>(attached, 0);
        if (callback)
            Core::Async::enqueue(callback, index, result);
        cpu.m_gpr[3] = result;
    }

    void ok(Core::Interpreter &cpu) { cpu.m_gpr[3] = 0; }
} // namespace

std::uint32_t Core::Padscore::proButtons(std::uint32_t vpad, const std::array<float, 2> &leftStick, const std::array<float, 2> &rightStick)
{
    // {VPAD bit, WPAD_PRO bit}
    constexpr std::pair<std::uint32_t, std::uint32_t> buttons[] = {
            {0x8000, 0x0010}, // A
            {0x4000, 0x0040}, // B
            {0x2000, 0x0008}, // X
            {0x1000, 0x0020}, // Y
            {0x0800, 0x0002}, // left
            {0x0400, 0x8000}, // right
            {0x0200, 0x0001}, // up
            {0x0100, 0x4000}, // down
            {0x0080, 0x0080}, // ZL
            {0x0040, 0x0004}, // ZR
            {0x0020, 0x2000}, // L
            {0x0010, 0x0200}, // R
            {0x0008, 0x0400}, // plus
            {0x0004, 0x1000}, // minus
            {0x0002, 0x0800}, // home
            {0x20000, 0x10000}, // right stick click
            {0x40000, 0x20000}, // left stick click
    };
    std::uint32_t pro = 0;
    for (const auto &[from, to]: buttons)
        if (vpad & from)
            pro |= to;
    constexpr float tilt = 0.5f;
    const auto emulate = [&](const std::array<float, 2> &stick, std::uint32_t left, std::uint32_t right, std::uint32_t down, std::uint32_t up) {
        if (stick[0] <= -tilt)
            pro |= left;
        if (stick[0] >= tilt)
            pro |= right;
        if (stick[1] <= -tilt)
            pro |= down;
        if (stick[1] >= tilt)
            pro |= up;
    };
    emulate(leftStick, 0x00040000, 0x00080000, 0x00100000, 0x00200000);
    emulate(rightStick, 0x00400000, 0x00800000, 0x01000000, 0x02000000);
    return pro;
}

void Core::Padscore::refresh(Core::Interpreter &cpu)
{
    for (std::uint32_t index = 0; index < kChannels; ++index) {
        const bool connected = cpu.m_renderer && cpu.m_renderer->controller_connected(index);
        announce(index, connected);
        // The system samples connected controllers continuously; here at most twice a frame,
        // however often the title reads its GamePad.
        auto &channel = g_channels[index];
        const auto now = cpu.m_scheduler.now();
        if (connected && channel.samplingCallback && now - channel.sampledAt >= Core::Timing::swapTicks(1) / 2) {
            channel.sampledAt = now;
            Core::Async::enqueue(channel.samplingCallback, index);
        }
    }
}

void RegisterPadscoreFunctions()
{
    g_channels = {};
    auto &sh = Core::syscallHandler;
    sh.registerSyscall("KPADRead", hle_KPADRead);
    sh.registerSyscall("KPADReadEx", hle_KPADReadEx);
    sh.registerSyscall("WPADProbe", hle_WPADProbe);
    sh.registerSyscall("KPADSetConnectCallback", hle_SetConnectCallback);
    sh.registerSyscall("WPADSetConnectCallback", hle_SetConnectCallback);
    sh.registerSyscall("WPADIsMplsAttached", hle_WPADIsMplsAttached);
    sh.registerSyscall("WPADSetExtensionCallback", hle_SetExtensionCallback);
    sh.registerSyscall("KPADSetSamplingCallback", hle_SetSamplingCallback);
    sh.registerSyscall("WPADSetSamplingCallback", hle_SetSamplingCallback);
    sh.registerSyscall("WPADGetInfo", hle_WPADGetInfo);
    sh.registerSyscall("WPADGetInfoAsync", hle_WPADGetInfoAsync);
    for (const char *name: {"KPADEnableMpls", "KPADDisableMpls", "WPADControlMotor", "WPADDisconnect", "WPADControlSpeaker", "WPADSendStreamData"})
        sh.registerSyscall(name, ok);
}
