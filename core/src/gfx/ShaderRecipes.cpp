/*
** EPITECH PROJECT, 2026
** core
** File description:
** ShaderRecipes -- what each shader and pipeline a game used was made from
*/

#include "gfx/ShaderRecipes.hpp"

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <optional>
#include <span>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

#include "gfx/PipelineBlobStore.hpp"

namespace Core::Gfx {
    namespace {
        using Words = std::vector<std::uint32_t>;
        constexpr std::uint32_t kFileMagic[2]{0x554D4557u, 0x31504352u}; // "WEMURCP1"
        constexpr std::uint32_t kRecordMagic = 0x45504352u; // "RCPE"
        constexpr std::size_t kRecordHeader = 5; // magic, type, payload words, name (two words)
        constexpr std::uint32_t kMaxRecordWords = 1u << 18;
        constexpr std::uint64_t kMaxFileBytes = std::uint64_t{256} * 1024 * 1024;

        struct Descriptor {
                int fd;
                ~Descriptor()
                {
                    if (fd >= 0)
                        ::close(fd);
                }
        };
        bool privateOwner(const struct stat &info) { return info.st_uid == ::geteuid() && !(info.st_mode & 0077); }

        std::uint64_t nameOf(std::uint32_t type, const Words &words)
        {
            return hashBytes(words.data(), words.size() * sizeof(std::uint32_t), hashBytes(&type, sizeof(type)));
        }
        void put(Words &words, std::uint64_t value)
        {
            words.push_back(std::uint32_t(value));
            words.push_back(std::uint32_t(value >> 32));
        }

        // Reads a payload in order; ok() is false once it was too short or held a refused value.
        class Reader {
            public:
                explicit Reader(std::span<const std::uint32_t> words) : m_words(words) {}
                std::uint32_t next(std::uint32_t limit = 0xFFFFFFFFu)
                {
                    if (m_words.empty() || m_words.front() > limit) {
                        m_ok = false;
                        return 0;
                    }
                    const auto word = m_words.front();
                    m_words = m_words.subspan(1);
                    return word;
                }
                std::uint64_t next64()
                {
                    const std::uint64_t low = next();
                    return low | std::uint64_t(next()) << 32;
                }
                bool ok() const { return m_ok; }
                bool finished() const { return m_ok && m_words.empty(); }

            private:
                std::span<const std::uint32_t> m_words;
                bool m_ok{true};
        };

        constexpr unsigned kMaxTypes = 256;
        constexpr unsigned kMaxWindow = Latte::kUniformVectors;

        Words moduleWords(const ModuleRecipe &recipe, std::uint64_t program)
        {
            Words words{std::uint32_t(recipe.stage), recipe.lowering ? 1u : 0u};
            const auto &variant = recipe.variant;
            words.insert(words.end(), {variant.biasedDepth ? 1u : 0u, variant.fixedDepthBits, variant.alphaTested ? 6u : 7u, 0u,
                                       variant.programmableBorder ? 1u : 0u});
            if (!recipe.lowering)
                return words;
            const auto &lowering = *recipe.lowering;
            put(words, program);
            words.insert(words.end(), {std::uint32_t(lowering.kind), lowering.onlyColorZero ? 1u : 0u, lowering.scalarReference ? 1u : 0u,
                                       lowering.colorExport, lowering.positionRegister, lowering.frontFace, lowering.linearInputs,
                                       lowering.bufferWindow, lowering.vertexIndexSlot ? *lowering.vertexIndexSlot + 1 : 0u});
            words.insert(words.end(), lowering.bufferWindows.begin(), lowering.bufferWindows.end());
            words.insert(words.end(), lowering.strides.begin(), lowering.strides.end());
            words.push_back(std::uint32_t(lowering.resourceTypes.size()));
            for (const auto type: lowering.resourceTypes)
                words.push_back(std::uint32_t(type));
            words.push_back(std::uint32_t(lowering.slots.size()));
            words.insert(words.end(), lowering.slots.begin(), lowering.slots.end());
            return words;
        }

        template<class Programs>
        std::optional<ModuleRecipe> parseModule(std::span<const std::uint32_t> words, const Programs &programs)
        {
            using Kind = Latte::LoweringRecipe::Kind;
            Reader in(words);
            ModuleRecipe recipe;
            recipe.stage = ShaderStage(in.next(std::uint32_t(ShaderStage::Compute)));
            const bool lowered = in.next(1);
            recipe.variant.biasedDepth = in.next(1);
            recipe.variant.fixedDepthBits = in.next(24);
            recipe.variant.alphaTested = in.next(7) != 7; // files of earlier builds name the function,
            in.next(); // and the reference
            recipe.variant.programmableBorder = in.next(1);
            if (const auto bits = recipe.variant.fixedDepthBits; bits && bits != 16 && bits != 24)
                return std::nullopt;
            if (!lowered)
                return in.finished() && recipe.stage == ShaderStage::Vertex ? std::optional(recipe) : std::nullopt;
            const auto program = programs.find(in.next64());
            if (!in.ok() || program == programs.end())
                return std::nullopt;
            Latte::LoweringRecipe lowering;
            lowering.words = *program->second;
            lowering.kind = Kind(in.next(std::uint32_t(Kind::StreamOut)));
            lowering.onlyColorZero = in.next(1);
            lowering.scalarReference = in.next(1);
            lowering.colorExport = in.next(7);
            lowering.positionRegister = in.next(32);
            lowering.frontFace = in.next();
            lowering.linearInputs = in.next();
            lowering.bufferWindow = in.next(kMaxWindow);
            if (const auto slot = in.next(16))
                lowering.vertexIndexSlot = slot - 1;
            for (auto &window: lowering.bufferWindows)
                window = in.next(kMaxWindow);
            for (auto &stride: lowering.strides)
                stride = in.next();
            for (auto count = in.next(kMaxTypes); count && in.ok(); --count)
                lowering.resourceTypes.push_back(Latte::TextureType(in.next(std::uint32_t(Latte::TextureType::CubeSrgb))));
            for (auto count = in.next(8); count && in.ok(); --count)
                lowering.slots.push_back(in.next(7));
            const auto stage = lowering.kind == Kind::Vertex      ? ShaderStage::Vertex
                               : lowering.kind == Kind::StreamOut ? ShaderStage::Compute
                                                                  : ShaderStage::Fragment;
            if (!in.finished() || recipe.stage != stage)
                return std::nullopt;
            recipe.lowering = std::make_shared<const Latte::LoweringRecipe>(std::move(lowering));
            return recipe;
        }
    } // namespace

    std::string ShaderRecipes::filename(const std::string &executable)
    {
        return "recipes-" + std::to_string(hashBytes(executable.data(), executable.size())) + ".bin";
    }

    ShaderRecipes::ShaderRecipes(const std::string &directory, const std::string &executable, bool record)
    {
        if (directory.empty())
            return;
        // SpirvCompiler creates the directory; only a private one is used.
        const Descriptor dir{::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)};
        struct stat info{};
        if (dir.fd < 0 || ::fstat(dir.fd, &info) || !S_ISDIR(info.st_mode) || !privateOwner(info))
            return;
        const auto name = filename(executable);
        m_file = ::openat(dir.fd, name.c_str(),
                          (record ? O_RDWR | O_CREAT | O_APPEND : O_RDONLY) | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0600);
        if (m_file < 0)
            return;
        if (::fstat(m_file, &info) || !S_ISREG(info.st_mode) || !privateOwner(info) || info.st_nlink != 1) {
            ::close(std::exchange(m_file, -1));
            return;
        }
        m_recording = record && !::flock(m_file, LOCK_EX | LOCK_NB);
        read();
    }

    ShaderRecipes::~ShaderRecipes()
    {
        if (m_file >= 0)
            ::close(m_file);
    }

    void ShaderRecipes::read()
    {
        struct stat info{};
        if (::fstat(m_file, &info) || info.st_size < 0 || std::uint64_t(info.st_size) > kMaxFileBytes) {
            m_recording = false;
            return;
        }
        Words file(std::size_t(info.st_size) / sizeof(std::uint32_t));
        std::size_t bytes = 0;
        while (bytes < file.size() * sizeof(std::uint32_t)) {
            const auto n = ::pread(m_file, reinterpret_cast<char *>(file.data()) + bytes, file.size() * sizeof(std::uint32_t) - bytes,
                                   off_t(bytes));
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
                break;
            bytes += std::size_t(n);
        }
        file.resize(bytes / sizeof(std::uint32_t));
        std::size_t good = 0; // words read and understood: a session that died while writing leaves half a record after them
        if (file.size() >= std::size(kFileMagic) && std::equal(std::begin(kFileMagic), std::end(kFileMagic), file.begin())) {
            good = std::size(kFileMagic);
            while (file.size() - good >= kRecordHeader) {
                const auto *header = file.data() + good;
                const auto count = header[2];
                if (header[0] != kRecordMagic || count > kMaxRecordWords || count > file.size() - good - kRecordHeader)
                    break;
                const auto name = std::uint64_t(header[3]) | std::uint64_t(header[4]) << 32;
                Words words(header + kRecordHeader, header + kRecordHeader + count);
                if (nameOf(header[1], words) != name || !accept(Record(header[1]), name, std::move(words)))
                    ++m_damaged;
                good += kRecordHeader + count;
            }
        }
        m_bytes = good * sizeof(std::uint32_t);
        if (m_bytes == std::uint64_t(info.st_size) && good)
            return;
        m_damaged += info.st_size != 0;
        if (!m_recording)
            return;
        // Later records go after the last good one.
        if (::ftruncate(m_file, off_t(m_bytes)) ||
            (!good && ::write(m_file, kFileMagic, sizeof(kFileMagic)) != ssize_t(sizeof(kFileMagic))))
            m_recording = false;
        else if (!good)
            m_bytes = sizeof(kFileMagic);
    }

    bool ShaderRecipes::accept(Record type, std::uint64_t name, std::vector<std::uint32_t> words)
    {
        switch (type) {
            case Record::Program:
                m_programs.emplace(name, std::make_shared<const Words>(std::move(words)));
                return true;
            case Record::Module: {
                auto recipe = parseModule(words, m_programs);
                if (recipe)
                    m_modules.emplace(name, std::move(*recipe));
                return recipe.has_value();
            }
            case Record::Pipeline: {
                if (words.size() < 4)
                    return false;
                PipelineRecipe recipe{std::uint64_t(words[0]) | std::uint64_t(words[1]) << 32,
                                      std::uint64_t(words[2]) | std::uint64_t(words[3]) << 32,
                                      {words.begin() + 4, words.end()}};
                const auto stageOf = [&](std::uint64_t module) {
                    const auto found = m_modules.find(module);
                    return found == m_modules.end() ? std::optional<ShaderStage>{} : found->second.stage;
                };
                const auto first = stageOf(recipe.vertex);
                if (first == ShaderStage::Compute ? recipe.fragment != 0
                                                  : first != ShaderStage::Vertex || stageOf(recipe.fragment) != ShaderStage::Fragment)
                    return false;
                if (m_pipelineNames.insert(name).second)
                    m_pipelines.push_back(std::move(recipe));
                return true;
            }
        }
        return false;
    }

    void ShaderRecipes::append(Record type, std::uint64_t name, const std::vector<std::uint32_t> &words)
    {
        if (!m_recording)
            return;
        Words record{kRecordMagic, std::uint32_t(type), std::uint32_t(words.size())};
        put(record, name);
        record.insert(record.end(), words.begin(), words.end());
        const auto size = record.size() * sizeof(std::uint32_t);
        if (words.size() > kMaxRecordWords || m_bytes + size > kMaxFileBytes)
            return;
        ssize_t written;
        do
            written = ::write(m_file, record.data(), size);
        while (written < 0 && errno == EINTR);
        if (written == ssize_t(size))
            m_bytes += size;
        else // disk full: leave no half record behind, and stop
            m_recording = ::ftruncate(m_file, off_t(m_bytes)) && false;
    }

    std::uint64_t ShaderRecipes::addModule(const ModuleRecipe &recipe)
    {
        std::uint64_t program = 0;
        if (recipe.lowering) {
            program = nameOf(std::uint32_t(Record::Program), recipe.lowering->words);
            if (!m_programs.contains(program)) {
                append(Record::Program, program, recipe.lowering->words);
                m_programs.emplace(program, std::make_shared<const Words>(recipe.lowering->words));
            }
        }
        const auto words = moduleWords(recipe, program);
        const auto name = nameOf(std::uint32_t(Record::Module), words);
        if (m_modules.emplace(name, recipe).second)
            append(Record::Module, name, words);
        return name;
    }

    void ShaderRecipes::addPipeline(const PipelineRecipe &recipe)
    {
        Words words;
        put(words, recipe.vertex);
        put(words, recipe.fragment);
        words.insert(words.end(), recipe.state.begin(), recipe.state.end());
        const auto name = nameOf(std::uint32_t(Record::Pipeline), words);
        if (!m_pipelineNames.insert(name).second)
            return;
        m_pipelines.push_back(recipe);
        append(Record::Pipeline, name, words);
    }
} // namespace Core::Gfx
