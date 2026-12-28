/*
** EPITECH PROJECT, 2026
** core
** File description:
** GameShaders -- the shader programs found in a game's files
*/

#include "gfx/GameShaders.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>

#include "gfx/LatteProgram.hpp"
#include "gfx/LatteShaderLowering.hpp"
#include "gfx/PipelineBlobStore.hpp"

namespace Core::Gfx {
    namespace {
        using Bytes = std::span<const std::uint8_t>;
        constexpr std::size_t kMaxProgram = 0x10000; // the size a draw accepts
        constexpr std::size_t kMaxUnpacked = std::size_t{1} << 29;
        constexpr unsigned kMaxDepth = 4; // compressed files inside compressed files

        // Places in GX2VertexShader and GX2PixelShader.
        constexpr std::size_t kVertexSize = 0xD0, kVertexProgram = 0xD4, kPixelSize = 0xA4, kPixelProgram = 0xA8;

        template<bool Little = false>
        std::uint32_t word(Bytes data, std::size_t at)
        {
            const auto *p = data.data() + at;
            return Little ? std::uint32_t(p[3]) << 24 | p[2] << 16 | p[1] << 8 | p[0] : std::uint32_t(p[0]) << 24 | p[1] << 16 | p[2] << 8 | p[3];
        }
        bool magic(Bytes data, std::size_t at, const char (&name)[5]) { return !std::memcmp(data.data() + at, name, 4); }

        std::vector<std::uint8_t> unpackYaz0(Bytes in)
        {
            const std::size_t size = word(in, 4);
            if (size > kMaxUnpacked)
                return {};
            std::vector<std::uint8_t> out;
            out.reserve(std::min(size, in.size() * 64));
            std::size_t at = 16;
            while (out.size() < size && at < in.size()) {
                auto flags = in[at++];
                for (unsigned bit = 0; bit < 8 && out.size() < size; ++bit, flags <<= 1) {
                    if (flags & 0x80) {
                        if (at >= in.size())
                            return out;
                        out.push_back(in[at++]);
                        continue;
                    }
                    if (at + 1 >= in.size())
                        return out;
                    const std::size_t distance = (std::size_t(in[at] & 15) << 8 | in[at + 1]) + 1;
                    std::size_t length = in[at] >> 4;
                    at += 2;
                    if (length)
                        length += 2;
                    else if (at < in.size())
                        length = std::size_t(in[at++]) + 18;
                    if (distance > out.size())
                        return {}; // not a Yaz0 stream after all
                    for (; length && out.size() < size; --length)
                        out.push_back(out[out.size() - distance]);
                }
            }
            return out;
        }

        // Programs of a file, still where they were found.
        struct Found {
                std::vector<std::pair<std::size_t, std::uint32_t>> vertex, pixel; // place, index in the collection
        };

        class Collection {
            public:
                std::optional<std::uint32_t> add(bool isPixel, GameShader shader)
                {
                    auto hash = hashBytes(shader.words->data(), shader.words->size() * sizeof(std::uint32_t));
                    const std::array<unsigned, 5> header{shader.inputs, shader.positionRegister, shader.frontFace, shader.linearInputs, shader.colorMask};
                    hash = hashBytes(header.data(), sizeof(header), hash);
                    const std::lock_guard lock(m_mutex);
                    auto &programs = isPixel ? m_result.pixel : m_result.vertex;
                    const auto [known, inserted] = m_names[isPixel].try_emplace(hash, std::uint32_t(programs.size()));
                    if (inserted)
                        programs.push_back(std::move(shader));
                    return known->second;
                }
                void pair(std::uint32_t vertex, std::uint32_t pixel)
                {
                    const std::lock_guard lock(m_mutex);
                    m_pairs.emplace(vertex, pixel);
                }
                GameShaders take()
                {
                    m_result.pairs.assign(m_pairs.begin(), m_pairs.end());
                    return std::move(m_result);
                }

            private:
                std::mutex m_mutex;
                GameShaders m_result;
                std::unordered_map<std::uint64_t, std::uint32_t> m_names[2];
                std::set<std::pair<std::uint32_t, std::uint32_t>> m_pairs;
        };

        // The stage a program runs in, from what it exports: positions, or only colors. Data that is no
        // program ends without an export, or never.
        enum class Stage { None, Vertex, Pixel };
        Stage stageOf(const std::vector<std::uint32_t> &words)
        {
            bool color = false;
            for (std::size_t cf = 0; cf + 1 < words.size(); cf += 2) {
                const auto w0 = words[cf], w1 = words[cf + 1];
                if (Latte::isAluClause(w1)) {
                    if (std::size_t(w0 & 0x3FFFFF) * 2 >= words.size())
                        return Stage::None;
                    continue;
                }
                const auto op = Latte::cfInst(w1);
                if (op == Latte::CF_EXP || op == Latte::CF_EXP_DONE) {
                    const auto type = w0 >> 13 & 3;
                    if (type == 1)
                        return Stage::Vertex;
                    color |= type == 0;
                }
                if (Latte::cfEop(w1))
                    return color ? Stage::Pixel : Stage::None;
            }
            return Stage::None;
        }

        template<bool Little>
        std::optional<GameShader> readShader(Bytes data, std::size_t header, std::size_t program, std::size_t size, bool isPixel)
        {
            const auto registerAt = [&](std::size_t offset) { return word<Little>(data, header + offset); };
            if (size < 16 || size > kMaxProgram || size % 8 || program > data.size() || size > data.size() - program ||
                header + (isPixel ? kPixelProgram : kVertexProgram) + 4 > data.size())
                return std::nullopt;
            GameShader shader;
            const auto inputs = registerAt(isPixel ? 0x10 : 0x40);
            if (inputs > 32)
                return std::nullopt;
            std::vector<std::uint32_t> words(size / 4);
            for (std::size_t i = 0; i < words.size(); ++i)
                words[i] = word<true>(data, program + i * 4); // microcode is little-endian everywhere
            if (stageOf(words) != (isPixel ? Stage::Pixel : Stage::Vertex))
                return std::nullopt;
            shader.words = std::make_shared<const std::vector<std::uint32_t>>(std::move(words));
            shader.inputs = inputs ? inputs : 4;
            if (isPixel) {
                const auto control = registerAt(8), control1 = registerAt(12);
                shader.positionRegister = control & 0x100 ? (control >> 10) & 31 : 32;
                shader.frontFace = control1 & 0x100 ? control1 & 0x1FF00 : 0;
                for (unsigned i = 0; i < std::min(inputs, 16u); ++i)
                    shader.linearInputs |= registerAt(0x14 + i * 4) & 0x1000 ? 1u << i : 0;
                shader.colorMask = registerAt(0x94);
            }
            return shader;
        }

        // FSHA: structures and programs are named by pointers relative to their own place, and a
        // program entry points to the structures of its vertex, geometry and pixel shaders in turn.
        void readFsha(Bytes data, Collection &out)
        {
            std::unordered_map<std::size_t, std::uint32_t> vertex, pixel; // by place of the structure
            for (std::size_t at = kPixelProgram; at + 8 <= data.size(); at += 4) {
                const std::size_t offset = word(data, at), size = word(data, at - 4), mode = word(data, at + 4);
                if (mode > 3 || offset < 64 || size < 16 || size > kMaxProgram || size % 8 || at + offset + size > data.size())
                    continue;
                if (at >= kVertexProgram)
                    if (auto shader = readShader<false>(data, at - kVertexProgram, at + offset, size, false)) {
                        vertex[at - kVertexProgram] = *out.add(false, std::move(*shader));
                        continue;
                    }
                if (auto shader = readShader<false>(data, at - kPixelProgram, at + offset, size, true))
                    pixel[at - kPixelProgram] = *out.add(true, std::move(*shader));
            }
            if (vertex.empty() || pixel.empty())
                return;
            // These pointers go back as well as forward.
            const auto target = [&](std::size_t at) { return std::size_t(std::int64_t(at) + std::int32_t(word(data, at))); };
            for (std::size_t at = 0; at + 12 <= data.size(); at += 4) {
                const auto first = vertex.find(target(at));
                if (first == vertex.end())
                    continue;
                for (std::size_t next = at + 4; next <= at + 12 && next + 4 <= data.size(); next += 4)
                    if (const auto second = pixel.find(target(next)); second != pixel.end()) {
                        out.pair(first->second, second->second);
                        break;
                    }
            }
        }

        // GFD: a block with the structure, then one with the program, for each shader. `named` gives the
        // ranks of those that go together. Without it, a pixel shader goes with the vertex shader before it
        // or, when all the vertex shaders come first, with that of its rank.
        using Ranks = std::vector<std::pair<std::uint32_t, std::uint32_t>>;
        std::size_t readGfd(Bytes data, Collection &out, const Ranks &named = {})
        {
            std::size_t at = word(data, 4);
            std::optional<std::size_t> header;
            std::vector<std::optional<std::uint32_t>> vertex, pixel;
            std::vector<std::size_t> before; // vertex shaders read when each pixel shader is
            while (at + 32 <= data.size() && magic(data, at, "BLK{") && word(data, at + 4) == 32) {
                const std::size_t type = word(data, at + 16), size = word(data, at + 20), content = at + 32;
                if (size > data.size() - content)
                    break;
                if (type == 3 || type == 6)
                    header = content;
                else if ((type == 5 || type == 7) && header) {
                    const bool isPixel = type == 7;
                    std::optional<std::uint32_t> added;
                    if (*header + (isPixel ? kPixelProgram : kVertexProgram) <= data.size())
                        if (auto shader = readShader<false>(data, *header, content,
                                                            std::min<std::size_t>(size, word(data, *header + (isPixel ? kPixelSize : kVertexSize))),
                                                            isPixel))
                            added = out.add(isPixel, std::move(*shader));
                    if (isPixel)
                        before.push_back(vertex.size());
                    (isPixel ? pixel : vertex).push_back(added);
                    header.reset();
                }
                at = content + size;
                if (type == 1)
                    break;
            }
            for (const auto &[first, second]: named)
                if (first < vertex.size() && second < pixel.size() && vertex[first] && pixel[second])
                    out.pair(*vertex[first], *pixel[second]);
            if (!named.empty())
                return at;
            const bool ranked = vertex.size() == pixel.size();
            for (std::size_t i = 0; i < pixel.size(); ++i)
                if (const auto rank = ranked ? i : before[i] - 1; rank < vertex.size() && vertex[rank] && pixel[i])
                    out.pair(*vertex[rank], *pixel[i]);
            return at;
        }

        // Shader archive: a name, then binaries, the vertex shader of each variation before its pixel
        // shader. Everything is little-endian, the GX2 structures too. Programs are named by their distance
        // to the structure: it goes back to the first of identical ones.
        std::size_t readArchive(Bytes data, Collection &out)
        {
            const std::size_t length = word<true>(data, 8), name = word<true>(data, 20);
            if (length > data.size() || length < 40 || name > length - 32)
                return 4;
            data = data.first(length);
            std::size_t at = 24 + name;
            auto count = word<true>(data, at + 4);
            at += 8;
            std::optional<std::uint32_t> vertex;
            for (; count && at + 16 <= length; --count) {
                const std::size_t size = word<true>(data, at), type = word<true>(data, at + 4), header = at + 16;
                if (size < 16 || size > length - at || type > 2)
                    break;
                const bool isPixel = type == 1;
                std::optional<std::uint32_t> added;
                if (type != 2 && size > 16 + (isPixel ? kPixelProgram : kVertexProgram) + 4)
                    if (auto shader = readShader<true>(
                                data, header, header + std::int32_t(word<true>(data, header + (isPixel ? kPixelProgram : kVertexProgram))),
                                word<true>(data, header + (isPixel ? kPixelSize : kVertexSize)), isPixel))
                        added = out.add(isPixel, std::move(*shader));
                if (type == 0)
                    vertex = added;
                else if (isPixel) {
                    if (vertex && added)
                        out.pair(*vertex, *added);
                    vertex.reset();
                }
                at += size;
            }
            return length;
        }

        // Particle effects of the SDK: sections inside sections, each with the distance to its first child,
        // to the next one and to its data. All the shaders are in one GFD, all the vertex ones first, and
        // each emitter names its own by rank: a pair for each of the three ways it may be drawn.
        struct Effects {
                std::size_t shaders{}; // place of the GFD
                Ranks pairs;
        };
        void readEffects(Bytes data, std::size_t at, Effects &out, unsigned depth = 0)
        {
            constexpr std::size_t kNone = 0xFFFFFFFF, kPairs = 2324;
            while (at + 32 <= data.size()) {
                const std::size_t child = word(data, at + 8), next = word(data, at + 12), content = at + word(data, at + 20);
                if (magic(data, at, "EMTR") && content + kPairs + 24 <= data.size())
                    for (std::size_t pair = content + kPairs; pair < content + kPairs + 24; pair += 8)
                        out.pairs.emplace_back(word(data, pair), word(data, pair + 4));
                else if (magic(data, at, "SHDB") && content + 32 <= data.size() && magic(data, content, "Gfx2"))
                    out.shaders = content;
                if (child != kNone && child >= 32 && depth < 4)
                    readEffects(data, at + child, out, depth + 1);
                if (next == kNone || next < 32)
                    return;
                at += next;
            }
        }

        void scan(Bytes data, Collection &out, unsigned depth = 0)
        {
            for (std::size_t at = 0; at + 32 <= data.size(); at += 4) {
                const auto *p = data.data() + at;
                if (p[0] == 'Y' && magic(data, at, "Yaz0")) {
                    if (depth < kMaxDepth) {
                        const auto unpacked = unpackYaz0(data.subspan(at));
                        scan(unpacked, out, depth + 1);
                    }
                } else if (p[0] == 'F' && magic(data, at, "FSHA")) {
                    const std::size_t length = word(data, at + 12);
                    if (length > 64 && length <= data.size() - at) {
                        readFsha(data.subspan(at, length), out);
                        at += (length & ~std::size_t{3}) - 4;
                    }
                } else if (p[0] == 'E' && magic(data, at, "EFTB") && word(data, at + 4) == 20) { // the version whose emitters are known
                    Effects effects;
                    readEffects(data, at + 48, effects);
                    if (effects.shaders)
                        at = effects.shaders + (readGfd(data.subspan(effects.shaders), out, effects.pairs) & ~std::size_t{3}) - 4;
                } else if (p[0] == 'G' && magic(data, at, "Gfx2") && word(data, at + 4) == 32)
                    at += (readGfd(data.subspan(at), out) & ~std::size_t{3}) - 4;
                else if (p[0] == 'B' && magic(data, at, "BAHS"))
                    at += (readArchive(data.subspan(at), out) & ~std::size_t{3}) - 4;
            }
        }

        // A file seen as memory: only the pages that are read cost anything.
        struct Mapping {
                void *address{MAP_FAILED};
                std::size_t size{};
                Mapping(const std::filesystem::path &path, std::size_t length) : size(length)
                {
                    const int file = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
                    if (file < 0)
                        return;
                    struct stat info{};
                    if (!::fstat(file, &info) && S_ISREG(info.st_mode) && std::size_t(info.st_size) == size)
                        address = ::mmap(nullptr, size, PROT_READ, MAP_PRIVATE, file, 0);
                    ::close(file);
                    if (address != MAP_FAILED)
                        ::madvise(address, size, MADV_SEQUENTIAL);
                }
                ~Mapping()
                {
                    if (address != MAP_FAILED)
                        ::munmap(address, size);
                }
                Mapping(const Mapping &) = delete;
                Mapping &operator=(const Mapping &) = delete;
        };
    } // namespace

    GameShaders findGameShaders(std::span<const std::uint8_t> file)
    {
        Collection found;
        scan(file, found);
        return found.take();
    }

    GameShaders findGameShaders(const std::vector<std::filesystem::path> &folders, unsigned threads,
                                const std::function<bool(std::uint64_t, std::uint64_t)> &progress)
    {
        namespace fs = std::filesystem;
        std::vector<std::pair<std::uint64_t, fs::path>> files;
        std::uint64_t total = 0;
        std::unordered_set<std::string> hidden;
        for (const auto &folder: folders) {
            std::error_code error;
            for (fs::recursive_directory_iterator it(folder, fs::directory_options::skip_permission_denied, error), end; !error && it != end;
                 it.increment(error))
                if (std::error_code ignored; it->is_regular_file(ignored) && !it->is_symlink(ignored))
                    if (const auto size = it->file_size(ignored);
                        !ignored && hidden.insert(it->path().lexically_relative(folder).string()).second && size >= 64) {
                        files.emplace_back(size, it->path());
                        total += size;
                    }
        }
        std::ranges::sort(files, std::greater{}); // the longest first: threads end together
        Collection found;
        std::atomic<std::size_t> next{};
        std::atomic<std::uint64_t> done{};
        std::atomic<bool> stopping{};
        const auto work = [&] {
            for (std::size_t index; !stopping && (index = next.fetch_add(1)) < files.size();) {
                const auto &[size, path] = files[index];
                if (const Mapping file(path, size); file.address != MAP_FAILED)
                    scan({static_cast<const std::uint8_t *>(file.address), size}, found);
                if (progress && !progress(done += size, total))
                    stopping = true;
            }
        };
        std::vector<std::thread> workers;
        for (unsigned i = 1; i < std::clamp(threads, 1u, 64u); ++i)
            workers.emplace_back(work);
        work();
        for (auto &worker: workers)
            worker.join();
        auto result = found.take();
        result.files = files.size();
        result.bytes = total;
        return result;
    }

    std::vector<ModuleRecipe> expectedVertexShaders(const GameShader &program)
    {
        const auto declaration = Latte::decodeProgram(*program.words);
        auto shader = Latte::lowerVertexShader(*declaration);
        // Arrays are lowered again, with the uniform windows of the first shader.
        std::vector<Latte::TextureType> types;
        for (const auto &texture: shader.textures)
            if (const auto expected = Latte::expectedTypes(*program.words);
                texture.resource < expected.size() && expected[texture.resource] == Latte::TextureType::TwoDArray) {
                types.resize(18);
                types[texture.resource] = Latte::TextureType::TwoDArray;
            }
        if (shader && !types.empty()) {
            Latte::UniformBufferWindows windows{};
            for (const auto &buffer: shader.uniformBuffers)
                windows[buffer.bank] = buffer.count;
            shader = Latte::lowerVertexShader(*declaration, types, 0, windows);
        }
        std::vector<ModuleRecipe> recipes;
        if (!shader)
            return recipes;
        // Draws renumber their vertices: a program that reads its index gets it from an attribute.
        // One that reads its instance does too, when there is more than one.
        const auto indexed = (shader.readsVertexIndex || shader.readsInstanceIndex) && program.inputs < 16
                                     ? Latte::withVertexIndexAttribute(shader, program.inputs)
                                     : Latte::VertexShader{};
        if (!shader.readsVertexIndex || !indexed)
            recipes.push_back({ShaderStage::Vertex, shader.recipe, {}});
        if (indexed.recipe)
            recipes.push_back({ShaderStage::Vertex, indexed.recipe, {}});
        return recipes;
    }

    namespace {
        // The shaders writing one color target. As Gx2Replayer::fragmentShader() chooses: some programs
        // take the slower translation that follows the reference interpreter, always or when their
        // textures have mip levels.
        std::vector<Latte::FragmentShader> singleTarget(const GameShader &program, const Latte::Program &declaration, unsigned target)
        {
            const auto types = Latte::expectedTypes(*program.words);
            std::vector<Latte::FragmentShader> shaders{Latte::lowerFragmentShader(declaration, types, true, target, program.positionRegister,
                                                                                  program.frontFace, program.linearInputs)};
            const auto &shader = shaders.front();
            const bool mips = shader.requiresDerivativeFreeSampling &&
                              std::ranges::any_of(shader.textures, [](const auto &texture) { return texture.implicitLod; });
            if (shader.escapedQuadWrite || mips)
                if (auto reference = Latte::lowerReferenceColor(declaration, types, target, program.positionRegister, program.frontFace,
                                                                program.linearInputs)) {
                    if (shader.escapedQuadWrite)
                        shaders.clear();
                    shaders.insert(shaders.begin(), std::move(reference));
                }
            // The GPU path has 16 texture bindings; a few programs of BotW read 17.
            std::erase_if(shaders, [](const auto &lowered) { return !lowered || lowered.textures.size() > 16; });
            return shaders;
        }
    } // namespace

    std::vector<ModuleRecipe> expectedPixelShaders(const GameShader &program)
    {
        const auto targets = program.colorTargets();
        const auto types = Latte::expectedTypes(*program.words);
        const auto declaration = Latte::decodeProgram(*program.words);
        auto shaders = singleTarget(program, *declaration, 0);
        if (targets > 1 && !shaders.empty()) {
            // One shader for all of them, or one for each when their masks differ.
            constexpr std::array<unsigned, 8> slots{0, 1, 2, 3, 4, 5, 6, 7};
            std::vector<Latte::FragmentShader> combined;
            for (const auto &shader: shaders)
                combined.push_back(Latte::lowerColorExports(*declaration, types, std::span(slots).first(targets), program.positionRegister,
                                                            shader.scalarReference, program.frontFace, program.linearInputs));
            if (std::ranges::all_of(combined, [](const auto &shader) { return bool(shader); }))
                shaders = std::move(combined);
            else
                for (unsigned target = 1; target < targets; ++target)
                    std::ranges::move(singleTarget(program, *declaration, target), std::back_inserter(shaders));
        }
        std::vector<ModuleRecipe> recipes;
        for (const auto &shader: shaders)
            recipes.push_back({ShaderStage::Fragment, shader.recipe, {}});
        // Nothing in the files tells which materials are cut out by an alpha test.
        for (const auto &shader: shaders)
            if (shader.exportsColor)
                recipes.push_back({ShaderStage::Fragment, shader.recipe, {.alphaTested = true}});
        return recipes;
    }
    std::vector<ModuleRecipe> colorlessPixelShaders()
    {
        const auto program = Latte::decodeProgram({Latte::kColorlessProgram.begin(), Latte::kColorlessProgram.end()});
        const auto recipe = Latte::lowerFragmentShader(*program).recipe;
        return {{ShaderStage::Fragment, recipe, {}}, {ShaderStage::Fragment, recipe, {.biasedDepth = true}}};
    }

    std::vector<ModuleRecipe> cutoutPixelShaders(const GameShader &program)
    {
        // Longer programs light what they draw: shadow maps have their own.
        std::vector<ModuleRecipe> recipes;
        if (!program.colorTargets() || program.words->size() > 192)
            return recipes;
        for (const auto &shader: singleTarget(program, *Latte::decodeProgram(*program.words), 0))
            if (shader.exportsColor && !shader.textures.empty())
                for (const bool bias: {false, true}) {
                    recipes.push_back({ShaderStage::Fragment, shader.recipe, {.biasedDepth = bias, .alphaTested = true}});
                    if (shader.kills)
                        recipes.push_back({ShaderStage::Fragment, shader.recipe, {.biasedDepth = bias}});
                }
        return recipes;
    }
} // namespace Core::Gfx
