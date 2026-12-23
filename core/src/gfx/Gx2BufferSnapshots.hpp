#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

#include "cpu/memory/Memory.hpp"
#include "gfx/Gx2CommandStream.hpp"

namespace Core::Gfx {
    // Host-owned versions let replay read a submitted frame while the CPU fills
    // the following frame. Tracked, unchanged static buffers share their bytes.
    class Gx2BufferSnapshots {
        public:
            void capture(Gx2CommandStream &stream, const Memory &memory)
            {
                using Range = std::pair<std::uint64_t, std::uint64_t>;
                std::vector<Range> requested, produced;
                const auto rememberBindings = [&] {
                    for (const auto &range: m_state.attributes)
                        if (range.second > range.first)
                            requested.push_back(range);
                    for (const auto &range: m_state.outputs)
                        if (range.second > range.first)
                            produced.push_back(range);
                };
                rememberBindings();
                stream.forEachBufferCommand([&](const Gx2Command &command) {
                    if (command.type == Gx2Cmd::SetContextState) {
                        if (m_context)
                            m_contexts[m_context] = m_state;
                        m_context = command.gpr[0];
                        if (m_context)
                            if (const auto found = m_contexts.find(m_context); found != m_contexts.end())
                                m_state = found->second;
                        rememberBindings();
                    }
                    if (command.type == Gx2Cmd::SetStreamOutBuffer && command.payload.size() == 8) {
                        const auto &p = command.payload;
                        const auto address = p[1] ? p[1] : p[6];
                        const auto bytes = p[1] ? std::uint64_t(p[0]) : std::uint64_t(p[4]) * p[5];
                        if (command.gpr[0] < m_state.outputs.size())
                            m_state.outputs[command.gpr[0]] = {address, std::uint64_t(address) + bytes};
                        if (address && bytes)
                            produced.emplace_back(address, std::uint64_t(address) + bytes);
                    }
                    if (command.type == Gx2Cmd::SetAttribBuffer && command.gpr[0] < m_state.attributes.size()) {
                        // Fetches can read up to a vector past the declared stride.
                        const auto address = command.gpr[3];
                        const auto bytes = std::size_t(command.gpr[1]);
                        auto &range = m_state.attributes[command.gpr[0]];
                        range = {address, std::uint64_t(address) + bytes + (bytes && memory.hostPtr(address, bytes + 16) ? 16 : 0)};
                        if (address && bytes)
                            requested.push_back(range);
                    }
                    if (command.type == Gx2Cmd::DrawIndexedEx && command.gpr[3]) {
                        const auto type = command.gpr[2] & 15;
                        if (type == 0 || type == 1 || type == 4 || type == 9) {
                            const auto count = std::min(command.gpr[1], 0x10000u);
                            requested.emplace_back(command.gpr[3],
                                                   std::uint64_t(command.gpr[3]) + std::uint64_t(count) * (type == 1 || type == 9 ? 4 : 2));
                        }
                    }
                });
                // Replay may still be writing what the previous frame bound for output, even where this
                // frame binds something else: those reads also stay with replay, which runs in order.
                auto previous = std::exchange(m_produced, produced);
                produced.insert(produced.end(), previous.begin(), previous.end());
                std::sort(requested.begin(), requested.end());
                std::vector<Range> ranges;
                for (const auto &[begin, end]: requested) {
                    if (end <= begin || end > 0x100000000ull ||
                        std::ranges::any_of(produced, [&](const Range &output) { return begin < output.second && output.first < end; }))
                        continue; // stream output is produced during this replay, not by the CPU
                    if (!ranges.empty() && begin <= ranges.back().second)
                        ranges.back().second = std::max(ranges.back().second, end);
                    else
                        ranges.emplace_back(begin, end);
                }
                auto &snapshots = stream.bufferSnapshots();
                snapshots.clear();
                for (const auto &[begin, end]: ranges) {
                    const auto address = static_cast<std::uint32_t>(begin);
                    const auto bytes = static_cast<std::size_t>(end - begin);
                    const auto *source = memory.hostPtr(address, bytes);
                    if (!source)
                        continue;
                    const auto key = (begin << 32) | bytes;
                    memory.watchWrites(address, bytes);
                    const auto generation = memory.writeGeneration(address, bytes);
                    auto &entry = m_entries[key];
                    if (entry.data.empty() || (!generation || generation != entry.generation)) {
                        const bool stamped = generation && memory.pageWriteStamps(address, bytes, m_stamps);
                        if (differs(entry, source, address, bytes, stamped)) {
                            if (m_bytes + bytes > 128ull * 1024 * 1024) {
                                // Keep in-flight snapshots alive through their shared owners.
                                m_entries.clear();
                                m_bytes = 0;
                                Gx2Payload data;
                                std::memcpy(data.overwrite((bytes + 3) / 4).data(), source, bytes);
                                snapshots.push_back({address, bytes, std::move(data), ++m_version});
                                continue;
                            }
                            m_bytes += entry.data.empty() ? bytes : 0;
                            // The previous version is usually still being replayed: write into the one
                            // before it, which replay has released, instead of a new zeroed buffer.
                            if (entry.data.shared()) {
                                std::swap(entry.data, entry.spare);
                                std::swap(entry.dataStamps, entry.spareStamps);
                            }
                            refresh(entry.data, entry.dataStamps, source, address, bytes, stamped);
                            entry.hash = ++m_version;
                        } else if (stamped)
                            entry.dataStamps = m_stamps;
                        entry.generation = generation;
                    }
                    snapshots.push_back({address, bytes, entry.data, entry.hash});
                }
            }

        private:
            struct Entry;
            // Calls `visit(offset, bytes)` for the parts of a range on the 4 KiB pages whose write
            // stamps differ from `stamps`, or for the whole range without comparable stamps.
            template<typename Visit>
            bool forChangedPages(const std::vector<std::uint32_t> &stamps, std::uint32_t address, std::size_t bytes, bool stamped,
                                 const Visit &visit) const
            {
                if (!stamped || stamps.size() != m_stamps.size())
                    return visit(0, bytes);
                for (std::size_t page = 0; page < m_stamps.size(); ++page) {
                    if (stamps[page] == m_stamps[page])
                        continue;
                    const auto from = page ? (std::size_t(address >> 12) + page) * 4096 - address : 0;
                    const auto to = std::min(bytes, (std::size_t(address >> 12) + page + 1) * 4096 - address);
                    if (visit(from, to - from))
                        return true;
                }
                return false;
            }
            // Whether memory differs from the latest version: only pages written since it was
            // copied can (a frame writes a few percent of the pages of its dynamic buffers).
            bool differs(const Entry &entry, const std::uint8_t *source, std::uint32_t address, std::size_t bytes, bool stamped) const
            {
                if (entry.data.empty())
                    return true;
                const auto *copy = reinterpret_cast<const std::uint8_t *>(std::as_const(entry.data).data());
                return forChangedPages(entry.dataStamps, address, bytes, stamped, [&](std::size_t offset, std::size_t length) {
                    return std::memcmp(source + offset, copy + offset, length) != 0;
                });
            }
            // Brings a version up to date with memory, copying only the pages written since it was
            // copied when it is not shared and its stamps are comparable.
            void refresh(Gx2Payload &data, std::vector<std::uint32_t> &stamps, const std::uint8_t *source, std::uint32_t address, std::size_t bytes,
                         bool stamped)
            {
                const auto words = (bytes + 3) / 4;
                if (data.shared() || data.size() != words)
                    stamps.clear();
                auto *copy = reinterpret_cast<std::uint8_t *>(data.overwrite(words).data());
                forChangedPages(stamps, address, bytes, stamped, [&](std::size_t offset, std::size_t length) {
                    std::memcpy(copy + offset, source + offset, length);
                    return false;
                });
                if (stamped)
                    stamps = m_stamps;
                else
                    stamps.clear();
            }
            struct State {
                    std::array<std::pair<std::uint64_t, std::uint64_t>, kAttribBuffers> attributes{};
                    std::array<std::pair<std::uint64_t, std::uint64_t>, 4> outputs{};
            };
            struct Entry {
                    Gx2Payload data, spare; // spare: the version before, recycled once replay drops it
                    std::vector<std::uint32_t> dataStamps, spareStamps; // page write stamps each version matches
                    std::optional<std::uint64_t> generation;
                    std::uint64_t hash{};
            };
            std::unordered_map<std::uint64_t, Entry> m_entries;
            std::vector<std::uint32_t> m_stamps; // the range being captured
            std::uint64_t m_bytes{};
            // Versions identify snapshot bytes for the frame-identical skip: hashing every changed
            // buffer cost milliseconds per frame, and changed bytes never repeat a version.
            std::uint64_t m_version{};
            State m_state;
            std::vector<std::pair<std::uint64_t, std::uint64_t>> m_produced; // stream output ranges of the last frame
            std::uint32_t m_context{};
            std::unordered_map<std::uint32_t, State> m_contexts;
    };
} // namespace Core::Gfx
