#pragma once

#include <QLocalSocket>
#include <QString>
#include <array>
#include <deque>

#include "frontend/SharedFrameBuffer.hpp"
#include "gfx/HostPresenter.hpp"

namespace Core::Frontend {
    // Lives in the isolated core process, on its execution thread. Qt owns no game window here.
    class QtHostPresenter final : public Gfx::HostPresenter {
        public:
            explicit QtHostPresenter(const QString &serverName);
            bool connected() const override;
            std::vector<Command> poll(std::chrono::milliseconds wait = {}) override;
            bool present(std::span<const std::uint8_t> rgba, std::uint32_t width, std::uint32_t height, const Statistics &statistics) override;
            bool presentDrc(std::span<const std::uint8_t> rgba, std::uint32_t width, std::uint32_t height) override;
            void paused(bool value, const Statistics &statistics) override;
            Gfx::GamepadState gamepad() const override { return m_gamepad; }
            Gfx::ControllerState takeController(std::size_t channel) override;
            Gfx::ControllerState controller(std::size_t channel) const override
            {
                return channel < m_controllers.size() ? m_controllers[channel] : Gfx::ControllerState{};
            }

        private:
            bool send(const QByteArray &body, std::span<const std::uint8_t> payload = {});
            void receive(std::chrono::milliseconds wait);
            [[nodiscard]] bool quiet() const; // connected, with nothing to read or write
            QLocalSocket m_socket;
            QByteArray m_incoming;
            std::vector<Command> m_commands;
            Gfx::GamepadState m_gamepad;
            std::array<Gfx::ControllerState, Gfx::maxControllers> m_controllers;
            std::array<std::deque<Gfx::ControllerState>, Gfx::maxControllers> m_controllerSamples;
            quint64 m_sequence{}, m_acknowledged{};
            bool m_stopping{};
#ifdef __APPLE__
            WemuSession::SharedFrameWriter m_sharedFrames; // TV frames, see SharedFrameBuffer.hpp
#endif
    };
} // namespace Core::Frontend
