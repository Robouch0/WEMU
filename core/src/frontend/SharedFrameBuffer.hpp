#pragma once

// macOS: the TV frame goes from the core process to the window through two slots of a POSIX
// shared memory object instead of the session socket. The core copies each frame into slot
// `sequence % 2` and sends a SharedFrame message. Under the window's two-frame acknowledgement
// pipeline, a slot is rewritten only after the window has acknowledged the frame it last held,
// and the window copies a frame out as soon as it receives the message. Other platforms (and any
// failure here) keep sending pixels in Frame messages.

#ifdef __APPLE__
    #include <cstddef>
    #include <cstdint>
    #include <cstdlib>
    #include <fcntl.h>
    #include <string>
    #include <sys/mman.h>
    #include <sys/stat.h>
    #include <unistd.h>

namespace WemuSession {
    inline constexpr std::size_t sharedFrameSlots = 2;
    inline constexpr std::size_t sharedFrameMaxSlotBytes = std::size_t{4096} * 4096 * 4;

    // Core side: owns the object, and unlinks its name when replaced or destroyed.
    class SharedFrameWriter {
        public:
            SharedFrameWriter() = default;
            SharedFrameWriter(const SharedFrameWriter &) = delete;
            SharedFrameWriter &operator=(const SharedFrameWriter &) = delete;
            ~SharedFrameWriter() { reset(); }

            // A slot of at least `bytes`, creating a larger object (under a new name) when needed.
            bool reserve(std::size_t bytes)
            {
                if (m_map && bytes <= m_slotBytes)
                    return true;
                reset();
                if (!bytes || bytes > sharedFrameMaxSlotBytes)
                    return false;
                const auto page = std::size_t(getpagesize());
                const std::size_t slotBytes = (bytes + page - 1) / page * page;
                static unsigned serial = 0;
                // PSHMNAMLEN is 31 on Darwin.
                const auto name = "/wemu-" + std::to_string(getpid()) + "-" + std::to_string(serial++) + "-" + std::to_string(arc4random() & 0xFFFF);
                const int fd = shm_open(name.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600);
                if (fd < 0)
                    return false;
                void *map = MAP_FAILED;
                if (ftruncate(fd, off_t(slotBytes * sharedFrameSlots)) == 0)
                    map = mmap(nullptr, slotBytes * sharedFrameSlots, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
                close(fd);
                if (map == MAP_FAILED) {
                    shm_unlink(name.c_str());
                    return false;
                }
                m_map = static_cast<std::uint8_t *>(map);
                m_slotBytes = slotBytes;
                m_name = name;
                return true;
            }
            std::uint8_t *slot(std::uint64_t sequence) const { return m_map + (sequence % sharedFrameSlots) * m_slotBytes; }
            const std::string &name() const { return m_name; }
            std::size_t slotBytes() const { return m_slotBytes; }
            void reset()
            {
                if (m_map)
                    munmap(m_map, m_slotBytes * sharedFrameSlots);
                if (!m_name.empty())
                    shm_unlink(m_name.c_str()); // the window may have unlinked it already
                m_map = nullptr;
                m_slotBytes = 0;
                m_name.clear();
            }

        private:
            std::uint8_t *m_map{};
            std::size_t m_slotBytes{};
            std::string m_name;
    };

    // Window side: maps the object read-only and unlinks its name at once, so only the two
    // processes hold it. Only an object of this user, private to it, and of the announced size
    // is used.
    class SharedFrameReader {
        public:
            SharedFrameReader() = default;
            SharedFrameReader(const SharedFrameReader &) = delete;
            SharedFrameReader &operator=(const SharedFrameReader &) = delete;
            ~SharedFrameReader() { reset(); }

            const std::uint8_t *slot(const std::string &name, std::size_t slotBytes, std::uint32_t slot)
            {
                if (slot >= sharedFrameSlots || !slotBytes || slotBytes > sharedFrameMaxSlotBytes || name.size() < 2 || name.size() > 31 ||
                    name.compare(0, 6, "/wemu-") != 0)
                    return nullptr;
                if (!m_map || name != m_name || slotBytes != m_slotBytes) {
                    reset();
                    const int fd = shm_open(name.c_str(), O_RDONLY);
                    if (fd < 0)
                        return nullptr;
                    shm_unlink(name.c_str());
                    struct stat info{};
                    void *map = MAP_FAILED;
                    if (fstat(fd, &info) == 0 && info.st_uid == geteuid() && !(info.st_mode & 0077) &&
                        std::uint64_t(info.st_size) >= slotBytes * sharedFrameSlots)
                        map = mmap(nullptr, slotBytes * sharedFrameSlots, PROT_READ, MAP_SHARED, fd, 0);
                    close(fd);
                    if (map == MAP_FAILED)
                        return nullptr;
                    m_map = static_cast<const std::uint8_t *>(map);
                    m_slotBytes = slotBytes;
                    m_name = name;
                }
                return m_map + std::size_t(slot) * m_slotBytes;
            }
            void reset()
            {
                if (m_map)
                    munmap(const_cast<std::uint8_t *>(m_map), m_slotBytes * sharedFrameSlots);
                m_map = nullptr;
                m_slotBytes = 0;
                m_name.clear();
            }

        private:
            const std::uint8_t *m_map{};
            std::size_t m_slotBytes{};
            std::string m_name;
    };
} // namespace WemuSession
#endif
