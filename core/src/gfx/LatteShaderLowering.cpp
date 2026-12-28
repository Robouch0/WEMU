#include "gfx/LatteShaderLowering.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <bitset>
#include <format>
#include <map>
#include <set>
#include <stdexcept>

#include "gfx/UniformBufferFetch.hpp"

namespace Core::Gfx::Latte {
    std::shared_ptr<const FragmentShader> FragmentShaderCache::get(const std::vector<std::uint32_t> &words,
                                                                   std::span<const TextureType> resourceTypes, bool onlyColorZero,
                                                                   unsigned colorExport, unsigned positionRegister, unsigned frontFace,
                                                                   unsigned linearInputs)
    {
        // Missing resource types default to 2D, so trailing defaults are equivalent.
        while (!resourceTypes.empty() && resourceTypes.back() == TextureType::TwoD)
            resourceTypes = resourceTypes.first(resourceTypes.size() - 1);
        if (const auto found = m_entries.find(KeyView{words, resourceTypes, onlyColorZero, colorExport, positionRegister, frontFace, linearInputs});
            found != m_entries.end()) {
            ++m_hits;
            return found->second;
        }
        ++m_misses;
        Key key{words, {resourceTypes.begin(), resourceTypes.end()}, onlyColorZero, colorExport, positionRegister, frontFace, linearInputs};
        auto shader = std::make_shared<const FragmentShader>(
                lowerFragmentShader(*decodeProgram(words), resourceTypes, onlyColorZero, colorExport, positionRegister, frontFace, linearInputs));
        constexpr std::size_t maxBytes = std::size_t{256} * 1024 * 1024;
        const auto bytes = words.size() * sizeof(std::uint32_t) + resourceTypes.size() * sizeof(TextureType) + shader->source.size() +
                           shader->error.size() + shader->textures.size() * sizeof(TextureBinding);
        if (bytes <= maxBytes) {
            if (m_entries.size() >= maxEntries || bytes > maxBytes - m_bytes) {
                m_entries.clear();
                m_bytes = 0;
            }
            m_entries.emplace(std::move(key), shader);
            m_bytes += bytes;
        }
        return shader;
    }

    namespace {

        // Monotone uniformity facts: masked writes can lose a fact but cannot
        // invent one. Only a proven all-lane overwrite can replace it. Constants
        // are uniform; interpolated inputs, relative reads and samples are not.
        class UniformValues {
            public:
                explicit UniformValues(bool vertexStage = false)
                {
                    for (auto &reg: registers)
                        reg.fill(true);
                    for (unsigned i = 0; i < 16; ++i)
                        registers[i + unsigned(vertexStage)].fill(false);
                    if (vertexStage)
                        registers[0][0] = false;
                }
                bool read(const Src &src) const
                {
                    if (src.rel)
                        return false;
                    if (src.sel < 128)
                        return registers[src.sel][src.chan];
                    if (src.sel == SRC_PV)
                        return previous[src.chan];
                    return src.sel != SRC_PS || scalar;
                }
                void write(const AluInst &in, bool value, bool allActive, bool maskUniform)
                {
                    const auto update = [&](bool &fact) {
                        if (allActive && !in.predSel)
                            fact = value;
                        else
                            fact = fact && value && maskUniform && (!in.predSel || predicate);
                    };
                    if (in.writeMask)
                        update(registers[in.dstGpr][in.dstChan]);
                    update(in.scalarSlot ? scalar : previous[in.dstChan]);
                }
                void merge(const UniformValues &other)
                {
                    for (unsigned reg = 0; reg < registers.size(); ++reg)
                        for (unsigned channel = 0; channel < 4; ++channel)
                            registers[reg][channel] = registers[reg][channel] && other.registers[reg][channel];
                    for (unsigned channel = 0; channel < 4; ++channel)
                        previous[channel] = previous[channel] && other.previous[channel];
                    scalar = scalar && other.scalar;
                    predicate = predicate && other.predicate;
                }
                std::array<std::array<bool, 4>, 128> registers{};
                std::array<bool, 4> previous{true, true, true, true};
                bool scalar{true}, predicate{true};
        };

        // Whole-quad ALU and fetches may write registers for inactive lanes. A lane-local
        // lowering is equivalent only while those extra writes stay unobservable:
        // no derivatives, mask updates, or reads after their mask is restored.
        struct EscapedQuadWrite : std::runtime_error {
            using std::runtime_error::runtime_error;
        };
        class WholeQuadWrites {
            public:
                void read(const Src &src, unsigned depth) const
                {
                    if (src.sel < 128 && src.chan < 4) {
                        if (src.rel)
                            for (const auto &reg: m_registers)
                                check(reg[src.chan], depth, src);
                        else
                            check(m_registers[src.sel][src.chan], depth, src);
                    } else if (src.sel == SRC_PV && src.chan < 4)
                        check(m_previous[src.chan], depth, src);
                    else if (src.sel == SRC_PS)
                        check(m_scalar, depth, src);
                }
                void write(const AluInst &in, unsigned depth, bool wholeQuad, bool unconditional)
                {
                    const auto update = [&](unsigned &scope) {
                        if (wholeQuad)
                            scope = std::max(scope, depth);
                        else if (in.predSel == 0 && (depth || unconditional))
                            scope = std::min(scope, depth);
                    };
                    if (in.writeMask)
                        update(m_registers[in.dstGpr][in.dstChan]);
                    update(in.scalarSlot ? m_scalar : m_previous[in.dstChan]);
                }
                void restore(unsigned depth)
                {
                    for (auto &reg: m_registers)
                        for (auto &scope: reg)
                            escape(scope, depth);
                    for (auto &scope: m_previous)
                        escape(scope, depth);
                    escape(m_scalar, depth);
                }
                void textureWrite(unsigned reg, unsigned channel, unsigned depth, bool wholeQuad, bool unconditional)
                {
                    if (wholeQuad)
                        m_registers[reg][channel] = std::max(m_registers[reg][channel], depth);
                    else if (depth || unconditional)
                        m_registers[reg][channel] = std::min(m_registers[reg][channel], depth);
                }
                void merge(const WholeQuadWrites &other)
                {
                    for (unsigned reg = 0; reg < m_registers.size(); ++reg)
                        for (unsigned channel = 0; channel < 4; ++channel)
                            m_registers[reg][channel] = std::max(m_registers[reg][channel], other.m_registers[reg][channel]);
                    for (unsigned channel = 0; channel < 4; ++channel)
                        m_previous[channel] = std::max(m_previous[channel], other.m_previous[channel]);
                    m_scalar = std::max(m_scalar, other.m_scalar);
                }

            private:
                static void check(unsigned scope, unsigned depth, const Src &src)
                {
                    if (scope > depth)
                        throw EscapedQuadWrite(std::format("whole-quad value escapes masked region: source={}.{} scope={} depth={}", src.sel,
                                                             src.chan, scope, depth));
                }
                static void escape(unsigned &scope, unsigned depth)
                {
                    // Once a scope has ended, another PUSH must not hide the
                    // escaped value. Only a proven unconditional overwrite can
                    // remove it; masked or predicated writes cannot.
                    if (scope > depth)
                        scope = 33;
                }
                std::array<std::array<unsigned, 4>, 128> m_registers{};
                std::array<unsigned, 4> m_previous{};
                unsigned m_scalar{};
        };

        struct LoweringConstants {
                FragmentShader &shader;
                std::array<unsigned, 2> bank{}, address{}, mode{};
                std::array<bool, 4> addressValid{};
                // R0.x and R0.w still hold the vertex and instance index.
                bool indexLive{}, instanceLive{};
                std::string read(const Src &src)
                {
                    if (src.sel >= 128 && src.sel < 192 && mode[(src.sel - 128) / 32]) {
                        const auto window = (src.sel - 128) / 32;
                        FragmentShader::UniformReference ref{bank[window], address[window] * 16 + (src.sel - 128) % 32};
                        auto it = std::find(shader.uniforms.begin(), shader.uniforms.end(), ref);
                        if (it == shader.uniforms.end()) {
                            if (shader.uniforms.size() >= 512)
                                throw std::runtime_error("uniform reference budget exceeded");
                            it = shader.uniforms.insert(it, ref);
                        }
                        return std::format("u.k[{}][{}]", std::distance(shader.uniforms.begin(), it), src.chan);
                    }
                    const auto index = src.sel >= 256 ? src.sel - 256 : src.sel - 128;
                    shader.constantRegisters = std::max(shader.constantRegisters, index + 1);
                    return std::format("u.c[{}][{}]", index, src.chan);
                }
        };
        // Previous-result registers: PV channels 0-3 and PS (slot 4). Every ALU slot writes one; only
        // later groups read them, so a write is emitted only while some later read can still see it.
        using ResultSlots = std::array<bool, 5>;
        bool predicated(const AluInst &in) { return in.predSel == 2 || in.predSel == 3; }
        unsigned resultSlot(const AluInst &in) { return in.scalarSlot ? 4u : in.dstChan; }
        ResultSlots previousResultReads(const std::vector<AluInst> &group)
        {
            ResultSlots reads{};
            for (const auto &in: group)
                for (unsigned operand = 0; operand < (in.op3 ? 3u : 2u); ++operand)
                    if (in.src[operand].sel == SRC_PV && in.src[operand].chan < 4)
                        reads[in.src[operand].chan] = true;
                    else if (in.src[operand].sel == SRC_PS)
                        reads[4] = true;
            return reads;
        }
        // Results a clause can leave for another clause (or its own next iteration): reads that come
        // before any unconditional write in their clause.
        ResultSlots externalResultReads(const Program &program)
        {
            ResultSlots external{};
            for (const auto &[key, groups]: program.clauses) {
                ResultSlots written{};
                for (const auto &group: groups) {
                    const auto reads = previousResultReads(group);
                    for (unsigned slot = 0; slot < 5; ++slot)
                        external[slot] |= reads[slot] && !written[slot];
                    for (const auto &in: group)
                        written[resultSlot(in)] |= !predicated(in);
                }
            }
            return external;
        }
        // Per group of a clause: which previous-result writes some later read can observe.
        std::vector<ResultSlots> liveResultWrites(const std::vector<std::vector<AluInst>> &groups, const ResultSlots &external)
        {
            std::vector<ResultSlots> live(groups.size());
            auto after = external;
            for (std::size_t g = groups.size(); g-- > 0;) {
                live[g] = after;
                for (const auto &in: groups[g])
                    if (!predicated(in))
                        after[resultSlot(in)] = false;
                const auto reads = previousResultReads(groups[g]);
                for (unsigned slot = 0; slot < 5; ++slot)
                    after[slot] |= reads[slot];
            }
            return live;
        }

        std::string source(const Src &s, const AluInst &instruction, LoweringConstants &constants)
        {
            if (s.chan > 3)
                throw std::runtime_error("invalid ALU source channel");
            // Direct reads are detected in the emitted code: unary operations also
            // encode R0.x in the operands they ignore.
            if (constants.indexLive && !s.chan && s.sel < 128 && s.rel)
                constants.shader.readsVertexIndex = true;
            if (constants.instanceLive && s.chan == 3 && s.sel < 128 && s.rel)
                constants.shader.readsInstanceIndex = true;
            std::string value;
            if (s.rel) {
                const auto indexMode = (instruction.raw0 >> 26) & 7;
                if ((s.sel >= 128 && s.sel < 256) || s.sel >= 512 || indexMode > 3 || !constants.addressValid[indexMode])
                    throw std::runtime_error("unsupported or uninitialized relative ALU source");
                if (s.sel < 128) {
                    const auto index = std::format("({}+ar[{}])", s.sel, indexMode);
                    value = std::format("({0}>=0 && {0}<128 ? r[clamp({0},0,127)][{1}] : uintBitsToFloat(2147483647u))", index, s.chan);
                } else {
                    constants.shader.constantRegisters = 256;
                    value = std::format("relativeConstant({}+ar[{}],{})", s.sel - 256, indexMode, s.chan);
                }
            } else if (s.sel < 128)
                value = std::format("r[{}][{}]", s.sel, s.chan);
            else if (s.sel < 192 || (s.sel >= 256 && s.sel < 512))
                value = constants.read(s);
            else
                switch (s.sel) {
                    case SRC_0:
                        value = "0.0";
                        break;
                    case SRC_1:
                        value = "1.0";
                        break;
                    case SRC_1_INT:
                        value = "uintBitsToFloat(1u)";
                        break;
                    case SRC_M_1_INT:
                        value = "uintBitsToFloat(4294967295u)";
                        break;
                    case SRC_HALF:
                        value = "0.5";
                        break;
                    case SRC_LITERAL:
                        value = std::format("uintBitsToFloat({}u)", std::bit_cast<std::uint32_t>(instruction.literal[s.chan]));
                        break;
                    case SRC_PV:
                        value = std::format("pv[{}]", s.chan);
                        break;
                    case SRC_PS:
                        value = "ps";
                        break;
                    default:
                        throw std::runtime_error(std::format("unsupported ALU source selector {}", s.sel));
                }
            if (s.abs)
                value = "abs(" + value + ")";
            if (s.neg)
                value = "(-(" + value + "))";
            return value;
        }

        std::string predicateCondition(const AluInst &in, LoweringConstants &constants)
        {
            if (in.op3)
                return {};
            std::string comparison;
            switch (in.op) {
                case OP2_PRED_SETE:
                case OP2_PRED_SETE_PUSH:
                case OP2_PRED_SETE_INT:
                    comparison = "==";
                    break;
                case OP2_PRED_SETGT:
                case OP2_PRED_SETGT_PUSH:
                case OP2_PRED_SETGT_INT:
                    comparison = ">";
                    break;
                case OP2_PRED_SETGE:
                case OP2_PRED_SETGE_PUSH:
                case OP2_PRED_SETGE_INT:
                    comparison = ">=";
                    break;
                case OP2_PRED_SETNE:
                case OP2_PRED_SETNE_PUSH:
                case OP2_PRED_SETNE_INT:
                    comparison = "!=";
                    break;
                default:
                    return {};
            }
            auto a = source(in.src[0], in, constants), b = source(in.src[1], in, constants);
            if (in.op >= OP2_PRED_SETE_INT) {
                a = "floatBitsToInt(" + a + ")";
                b = "floatBitsToInt(" + b + ")";
            }
            return "(" + a + comparison + b + ")";
        }

        std::string expression(const AluInst &in, LoweringConstants &constants)
        {
            // Mask updates are modeled only for predicate-set operations.
            const auto condition = predicateCondition(in, constants);
            // INDEX_MODE only affects relative operands; their AR validation is
            // performed by source(). Accept the four AR components and LOOP.
            const std::uint32_t destinationMask = in.op3 ? 0xEFFFFDFFu : condition.empty() ? 0xEFFFFFF3u : 0xEFFFFFFFu;
            if ((in.raw1 & ~destinationMask) || in.predSel == 1)
                throw std::runtime_error("unsupported ALU addressing or control flags");
            if (((in.raw0 >> 26) & 7) > 4)
                throw std::runtime_error("reserved ALU index mode");
            // R700 BANK_SWIZZLE schedules register-bank reads, not operand components.
            // Functional execution reads the pre-group state without bank contention.
            const auto bankSwizzle = (in.raw1 >> 18) & 7;
            if (bankSwizzle > (in.scalarSlot ? 3u : 5u))
                throw std::runtime_error("reserved ALU bank swizzle");
            if (!condition.empty())
                return in.op >= OP2_PRED_SETE_INT ? "uintBitsToFloat(" + condition + " ? 4294967295u : 0u)" : "(" + condition + " ? 1.0 : 0.0)";
            auto a = source(in.src[0], in, constants);
            const auto b = source(in.src[1], in, constants);
            if (in.op3) {
                const auto c = source(in.src[2], in, constants);
                switch (in.op) {
                    case OP3_MULADD:
                    case OP3_MULADD_IEEE:
                        return "(" + a + " * " + b + " + " + c + ")";
                    case OP3_MULADD_M2:
                    case OP3_MULADD_IEEE_M2:
                        return "((" + a + " * " + b + " + " + c + ") * 2.0)";
                    case OP3_MULADD_M4:
                    case OP3_MULADD_IEEE_M4:
                        return "((" + a + " * " + b + " + " + c + ") * 4.0)";
                    case OP3_MULADD_D2:
                    case OP3_MULADD_IEEE_D2:
                        return "((" + a + " * " + b + " + " + c + ") * 0.5)";
                    case OP3_CNDE:
                        return "(" + a + " == 0.0 ? " + b + " : " + c + ")";
                    case OP3_CNDGT:
                        return "(" + a + " > 0.0 ? " + b + " : " + c + ")";
                    case OP3_CNDGE:
                        return "(" + a + " >= 0.0 ? " + b + " : " + c + ")";
                    case OP3_CNDE_INT:
                        return "(floatBitsToUint(" + a + ") == 0u ? " + b + " : " + c + ")";
                    case OP3_CNDGT_INT:
                        return "(floatBitsToInt(" + a + ") > 0 ? " + b + " : " + c + ")";
                    case OP3_CNDGE_INT:
                        return "(floatBitsToInt(" + a + ") >= 0 ? " + b + " : " + c + ")";
                    default:
                        throw std::runtime_error(std::format("unsupported OP3 instruction {:#x}", in.op));
                }
            }
            switch (in.op) {
                case OP2_ADD:
                    return "(" + a + " + " + b + ")";
                case OP2_MUL:
                case OP2_MUL_IEEE:
                    return "(" + a + " * " + b + ")";
                case OP2_MIN:
                case OP2_MIN_DX10:
                    return "minReference(" + a + "," + b + ")";
                case OP2_MAX:
                case OP2_MAX_DX10:
                    return "maxReference(" + a + "," + b + ")";
                case OP2_AND_INT:
                    return "uintBitsToFloat(floatBitsToUint(" + a + ") & floatBitsToUint(" + b + "))";
                case OP2_OR_INT:
                    return "uintBitsToFloat(floatBitsToUint(" + a + ") | floatBitsToUint(" + b + "))";
                case OP2_XOR_INT:
                    return "uintBitsToFloat(floatBitsToUint(" + a + ") ^ floatBitsToUint(" + b + "))";
                case OP2_ADD_INT:
                    return "uintBitsToFloat(floatBitsToUint(" + a + ") + floatBitsToUint(" + b + "))";
                case OP2_MULLO_INT:
                case OP2_MULLO_UINT:
                    return "uintBitsToFloat(floatBitsToUint(" + a + ") * floatBitsToUint(" + b + "))";
                case OP2_SUB_INT:
                    return "uintBitsToFloat(floatBitsToUint(" + a + ") - floatBitsToUint(" + b + "))";
                case OP2_MAX_INT:
                    return "intBitsToFloat(max(floatBitsToInt(" + a + "),floatBitsToInt(" + b + ")))";
                case OP2_MIN_INT:
                    return "intBitsToFloat(min(floatBitsToInt(" + a + "),floatBitsToInt(" + b + ")))";
                case OP2_MAX_UINT:
                    return "uintBitsToFloat(max(floatBitsToUint(" + a + "),floatBitsToUint(" + b + ")))";
                case OP2_MIN_UINT:
                    return "uintBitsToFloat(min(floatBitsToUint(" + a + "),floatBitsToUint(" + b + ")))";
                case OP2_ASHR:
                    return "intBitsToFloat(floatBitsToInt(" + a + ") >> (floatBitsToUint(" + b + ") & 31u))";
                case OP2_LSHR:
                    return "uintBitsToFloat(floatBitsToUint(" + a + ") >> (floatBitsToUint(" + b + ") & 31u))";
                case OP2_LSHL:
                    return "uintBitsToFloat(floatBitsToUint(" + a + ") << (floatBitsToUint(" + b + ") & 31u))";
                case OP2_SETE:
                    return "(" + a + " == " + b + " ? 1.0 : 0.0)";
                case OP2_SETGT:
                    return "(" + a + " > " + b + " ? 1.0 : 0.0)";
                case OP2_SETGE:
                    return "(" + a + " >= " + b + " ? 1.0 : 0.0)";
                case OP2_SETNE:
                    return "(" + a + " != " + b + " ? 1.0 : 0.0)";
                // KILL* results are the kill condition; the commit marks the lane killed.
                case OP2_KILLE:
                    return "(" + a + " == " + b + " ? 1.0 : 0.0)";
                case OP2_KILLGT:
                    return "(" + a + " > " + b + " ? 1.0 : 0.0)";
                case OP2_KILLGE:
                    return "(" + a + " >= " + b + " ? 1.0 : 0.0)";
                case OP2_KILLNE:
                    return "(" + a + " != " + b + " ? 1.0 : 0.0)";
                case OP2_KILLGT_UINT:
                    return "uintBitsToFloat(floatBitsToUint(" + a + ") > floatBitsToUint(" + b + ") ? 1u : 0u)";
                case OP2_KILLGE_UINT:
                    return "uintBitsToFloat(floatBitsToUint(" + a + ") >= floatBitsToUint(" + b + ") ? 1u : 0u)";
                case OP2_KILLE_INT:
                    return "uintBitsToFloat(floatBitsToInt(" + a + ") == floatBitsToInt(" + b + ") ? 1u : 0u)";
                case OP2_KILLGT_INT:
                    return "uintBitsToFloat(floatBitsToInt(" + a + ") > floatBitsToInt(" + b + ") ? 1u : 0u)";
                case OP2_KILLGE_INT:
                    return "uintBitsToFloat(floatBitsToInt(" + a + ") >= floatBitsToInt(" + b + ") ? 1u : 0u)";
                case OP2_KILLNE_INT:
                    return "uintBitsToFloat(floatBitsToInt(" + a + ") != floatBitsToInt(" + b + ") ? 1u : 0u)";
                case OP2_SETE_DX10:
                    return "uintBitsToFloat(" + a + " == " + b + " ? 4294967295u : 0u)";
                case OP2_SETGE_DX10:
                    return "uintBitsToFloat(" + a + " >= " + b + " ? 4294967295u : 0u)";
                case OP2_SETNE_DX10:
                    return "uintBitsToFloat(" + a + " != " + b + " ? 4294967295u : 0u)";
                case OP2_SETE_INT:
                    return "uintBitsToFloat(floatBitsToUint(" + a + ") == floatBitsToUint(" + b + ") ? 4294967295u : 0u)";
                case OP2_SETNE_INT:
                    return "uintBitsToFloat(floatBitsToUint(" + a + ") != floatBitsToUint(" + b + ") ? 4294967295u : 0u)";
                case OP2_SETGE_INT:
                    return "uintBitsToFloat(floatBitsToInt(" + a + ") >= floatBitsToInt(" + b + ") ? 4294967295u : 0u)";
                case OP2_SETGT_INT:
                    return "uintBitsToFloat(floatBitsToInt(" + a + ") > floatBitsToInt(" + b + ") ? 4294967295u : 0u)";
                case OP2_FLT_TO_INT:
                    return "uintBitsToFloat(floatToIntBits(" + a + "))";
                case OP2_FLT_TO_UINT:
                    return "uintBitsToFloat(floatToUintBits(" + a + "))";
                case OP2_INT_TO_FLT:
                    return "float(floatBitsToInt(" + a + "))";
                case OP2_UINT_TO_FLT:
                    return "float(floatBitsToUint(" + a + "))";
                case OP2_SETGT_DX10:
                    return "uintBitsToFloat(" + a + " > " + b + " ? 4294967295u : 0u)";
                case OP2_DOT4:
                case OP2_DOT4_IEEE:
                    return "dotValue";
                case OP2_CUBE:
                    return std::format("cubeValue[{}]", in.dstChan);
                case OP2_MOV:
                    return a;
                case OP2_NOP:
                    return "0.0";
                case OP2_FLOOR:
                    return "floor(" + a + ")";
                case OP2_TRUNC:
                    return "truncReference(" + a + ")";
                case OP2_MOVA:
                    return "intBitsToFloat(addressReference(floor(" + a + "+0.5)))";
                case OP2_MOVA_FLOOR:
                    return "intBitsToFloat(addressReference(floor(" + a + ")))";
                case OP2_MOVA_INT:
                    return "intBitsToFloat(addressIntReference(floatBitsToInt(" + a + ")))";
                case OP2_SIN:
                    return "sin(" + a + "/0.1591549367)";
                case OP2_COS:
                    return "cos(" + a + "/0.1591549367)";
                case OP2_RNDNE:
                    return "roundEvenReference(" + a + ")";
                case OP2_FRACT:
                    return "fract(" + a + ")";
                case OP2_EXP_IEEE:
                    return "exp2(" + a + ")";
                case OP2_SQRT_IEEE:
                    return "sqrtReference(" + a + ")";
                case OP2_LOG_IEEE:
                    return "logReference(" + a + ")";
                case OP2_LOG_CLAMPED:
                    return "logClamped(" + a + ")";
                case OP2_RECIP_IEEE:
                    return "(" + a + " != 0.0 ? 1.0 / " + a + " : 0.0)";
                case OP2_RECIPSQRT_IEEE:
                    return "(" + a + " > 0.0 ? inversesqrt(" + a + ") : 0.0)";
                default:
                    throw std::runtime_error(std::format("unsupported OP2 instruction: op={:02X} words={:08X},{:08X}", in.op, in.raw0, in.raw1));
            }
        }

        // The accepted subset has only static GPR addressing. Separate locals
        // avoid a dynamically initialized 128-register private array and let both
        // SPIR-V and device compilers eliminate unused registers.
        std::string scalarizeRegisters(std::string body)
        {
            std::array<bool, 128> used{};
            std::size_t at = 0;
            while ((at = body.find("r[", at)) != std::string::npos) {
                // Match the GPR identifier, not a suffix such as the AR's ar[].
                if (at && ((body[at - 1] >= 'a' && body[at - 1] <= 'z') || (body[at - 1] >= 'A' && body[at - 1] <= 'Z') ||
                           (body[at - 1] >= '0' && body[at - 1] <= '9') || body[at - 1] == '_')) {
                    at += 2;
                    continue;
                }
                auto end = at + 2;
                unsigned reg = 0;
                if (end == body.size() || body[end] < '0' || body[end] > '9')
                    throw std::runtime_error("dynamic GPR addressing reached native emission");
                while (end < body.size() && body[end] >= '0' && body[end] <= '9')
                    reg = reg * 10 + unsigned(body[end++] - '0');
                if (reg >= used.size() || end == body.size() || body[end] != ']')
                    throw std::runtime_error("invalid native register index");
                used[reg] = true;
                const auto name = std::format("reg{}", reg);
                body.replace(at, end - at + 1, name);
                at += name.size();
            }
            std::string declarations;
            for (unsigned reg = 0; reg < used.size(); ++reg)
                if (used[reg])
                    declarations += std::format("vec4 reg{}=vec4(0.0);\n", reg);
            body.insert(body.find('\n') + 1, declarations);
            return body;
        }
        std::string select(const std::string &reg, unsigned selector)
        {
            if (selector < 4)
                return std::format("{}[{}]", reg, selector);
            if (selector == 4)
                return "0.0";
            if (selector == 5)
                return "1.0";
            throw std::runtime_error("unsupported component selector");
        }

        // The 16 interpolated values travel as separate variables at locations 0..15, not as one array,
        // so each fragment input can carry its own interpolation qualifier.
        std::string interfaceVariables(std::string_view direction, unsigned linearInputs = 0)
        {
            std::string declarations;
            for (unsigned i = 0; i < 16; ++i)
                declarations += std::format("layout(location={}) {}{} vec4 fragmentInput{};\n", i, linearInputs >> i & 1 ? "noperspective " : "",
                                            direction, i);
            return declarations;
        }

        std::string interfaceCopies()
        {
            std::string copies;
            for (unsigned i = 0; i < 16; ++i)
                copies += std::format("    fragmentInput{}=inputs[{}];\n", i, i);
            return copies;
        }

        // A forward JUMP or ELSE skips clauses only for lanes whose execute mask is off. The GPU
        // jumps only when the whole wavefront is off and otherwise runs the clauses masked, so
        // for compiler-generated code falling through is equivalent. This proves it per jump on
        // a lane's symbolic mask and stack: falling through, the lane stays inactive at every
        // clause before the target, and the jumping and falling lanes reach the same mask and
        // stack before anything reads them. Programs that pass are emitted without skip guards,
        // which drivers compile several times faster in long vertex programs.
        bool jumpsFallThrough(const std::vector<std::uint32_t> &words)
        {
            struct Op {
                    enum Kind : std::uint8_t { Guarded, Opaque, Alu, Jump, Else, Push, Pop } kind;
                    unsigned aluKind{}, target{}, count{};
            };
            std::vector<Op> ops;
            bool jumps = false;
            for (std::size_t cf = 0; cf + 1 < words.size(); cf += 2) {
                const auto w0 = words[cf], w1 = words[cf + 1];
                if (isAluClause(w1)) {
                    ops.push_back({Op::Alu, cfAluInst(w1)});
                    continue;
                }
                const auto op = cfInst(w1);
                if (op == 0x0A || op == 0x0D) {
                    ops.push_back({op == 0x0A ? Op::Jump : Op::Else, 0, w0, w1 & 7u});
                    jumps = true;
                } else if (op == 0x0B)
                    ops.push_back({Op::Push});
                else if (op == 0x0E)
                    ops.push_back({Op::Pop, 0, 0, w1 & 7u});
                else if (op == CF_TEX || op == CF_VTX || op == CF_VTX_TC || op == CF_EXP || op == CF_EXP_DONE)
                    ops.push_back({Op::Guarded}); // emitted under if(laneActive)
                else
                    ops.push_back({Op::Opaque});
                if (cfEop(w1) || op == CF_RETURN)
                    break;
            }
            if (!jumps)
                return true;
            // Mask values: kTrue, kFalse, or the unknown stack entry k >= 0 of the state at the jump.
            constexpr int kTrue = -1, kFalse = -2;
            struct Lane {
                    int active{};
                    std::vector<int> stack;
                    bool operator==(const Lane &) const = default;
            };
            const auto invert = [](Lane &lane) {
                // laneActive=activeStack[depth-1]&&!laneActive
                if (lane.stack.empty() || (lane.active != kTrue && lane.active != kFalse))
                    return false;
                lane.active = lane.active == kTrue ? kFalse : lane.stack.back();
                return true;
            };
            const auto pop = [](Lane &lane, unsigned count) {
                if (count > lane.stack.size())
                    return false;
                if (count) {
                    lane.active = lane.stack[lane.stack.size() - count];
                    lane.stack.resize(lane.stack.size() - count);
                }
                return true;
            };
            // Applies a clause's stack effects as emitted without jumps. Guarded and ALU clauses
            // read the mask on entry (a push before the ALU body leaves it unchanged).
            const auto step = [&](Lane &lane, const Op &op) {
                switch (op.kind) {
                    case Op::Alu:
                        if (op.aluKind == 9)
                            lane.stack.push_back(lane.active);
                        if (op.aluKind == 10 || op.aluKind == 11)
                            return pop(lane, op.aluKind - 9);
                        return op.aluKind != 15 || invert(lane);
                    case Op::Push:
                        lane.stack.push_back(lane.active);
                        return true;
                    case Op::Pop:
                        return pop(lane, op.count);
                    case Op::Else:
                        return invert(lane);
                    default:
                        return true;
                }
            };
            std::vector<unsigned> depths; // stack depth entering each clause
            unsigned depth = 0;
            for (const auto &op: ops) {
                depths.push_back(depth);
                const unsigned pushes = op.kind == Op::Push || (op.kind == Op::Alu && op.aluKind == 9);
                const unsigned pops = op.kind == Op::Pop                                             ? op.count
                                      : op.kind == Op::Alu && (op.aluKind == 10 || op.aluKind == 11) ? op.aluKind - 9
                                                                                                     : 0;
                if (depth + pushes < pops || ((op.kind == Op::Else || (op.kind == Op::Alu && op.aluKind == 15)) && !depth))
                    return false;
                depth = depth + pushes - pops;
            }
            for (std::size_t at = 0; at < ops.size(); ++at) {
                const auto &op = ops[at];
                if (op.kind != Op::Jump && op.kind != Op::Else)
                    continue;
                depth = depths[at];
                if (op.target <= at || op.target >= ops.size() || op.count > depth || depths[op.target] != depth - op.count)
                    return false;
                Lane falling;
                for (unsigned k = 0; k < depth; ++k)
                    falling.stack.push_back(int(k));
                // JUMP is taken by inactive lanes, ELSE by active ones; both may pop on the way.
                Lane jumping = falling;
                jumping.active = op.count ? jumping.stack[depth - op.count] : op.kind == Op::Jump ? kFalse : kTrue;
                jumping.stack.resize(depth - op.count);
                // Falling through, the JUMP's lane stays inactive and the ELSE turns the active lane off.
                falling.active = kFalse;
                for (auto skipped = at + 1; skipped < op.target; ++skipped) {
                    const auto kind = ops[skipped].kind;
                    if (kind == Op::Opaque || ((kind == Op::Guarded || kind == Op::Alu) && falling.active != kFalse) || !step(falling, ops[skipped]))
                        return false;
                }
                // From the target on both lanes run the same clauses: only stack moves may come
                // before they agree. Paths that never agree are never read again.
                for (auto next = std::size_t(op.target); next < ops.size() && jumping != falling; ++next) {
                    const auto kind = ops[next].kind;
                    if ((kind != Op::Push && kind != Op::Pop) || !step(jumping, ops[next]) || !step(falling, ops[next]))
                        return false;
                }
            }
            return true;
        }
    } // namespace

    namespace {
        // Calls visit(resource, the three words) for each instruction that samples or queries a texture.
        template<class Visit>
        void visitSamples(const std::vector<std::uint32_t> &words, const Visit &visit)
        {
            for (std::size_t cf = 0; cf + 1 < words.size(); cf += 2) {
                const auto w0 = words[cf], w1 = words[cf + 1];
                if (isAluClause(w1))
                    continue;
                if (cfInst(w1) == CF_TEX) {
                    const auto count = (((w1 >> 10) & 7) | ((w1 >> 16) & 8)) + 1;
                    for (unsigned i = 0; i < count; ++i) {
                        const auto offset = std::uint64_t(w0) * 2 + std::uint64_t(i) * 4;
                        if (offset + 3 >= words.size())
                            break;
                        // Constant fetches, cube indices and gradients sample nothing by themselves.
                        const auto op = words[offset] & 31;
                        if (op == 0x06 || op == 0x0F || op == 0x10 || op == 0x11 || op == 0x12 || op == 0x13 || op == 0x18 || op == 0x1B)
                            visit((words[offset] >> 8) & 255, std::span(words).subspan(offset, 3));
                    }
                }
                if (cfEop(w1) || cfInst(w1) == CF_RETURN)
                    break;
            }
        }
        // Resources a program always addresses with an unnormalized third coordinate: the layer of an
        // array. Compilers normalize the coordinates of every other kind of texture, and of the
        // components they do not use.
        std::bitset<256> layeredResources(const std::vector<std::uint32_t> &words)
        {
            std::bitset<256> layered, other;
            visitSamples(words, [&](unsigned resource, std::span<const std::uint32_t> instruction) {
                (instruction[1] >> 30 & 1 ? other : layered).set(resource);
            });
            return layered & ~other;
        }
    } // namespace
    std::vector<TextureType> expectedTypes(const std::vector<std::uint32_t> &words)
    {
        // Cube coordinates come from the CUBE instruction, which puts the face in the last component.
        bool cubes = false;
        for (std::size_t cf = 0; cf + 1 < words.size(); cf += 2) {
            const auto w0 = words[cf], w1 = words[cf + 1];
            if (isAluClause(w1)) {
                const auto first = std::size_t(w0 & 0x3FFFFF) * 2, count = std::size_t((w1 >> 18) & 127) + 1;
                for (auto at = first; at < first + count * 2 && at + 1 < words.size(); at += 2)
                    cubes |= !((words[at + 1] >> 15) & 7) && ((words[at + 1] >> 7) & 0x7FF) == OP2_CUBE;
            } else if (cfEop(w1))
                break;
        }
        std::vector<TextureType> types;
        const auto layered = layeredResources(words);
        visitSamples(words, [&](unsigned resource, std::span<const std::uint32_t> instruction) {
            const auto x = instruction[2] >> 20 & 7, y = instruction[2] >> 23 & 7, z = instruction[2] >> 26 & 7;
            TextureType type = TextureType::TwoD;
            if (layered[resource])
                type = TextureType::TwoDArray;
            else if (instruction[1] >> 30 & 1 && z < 4)
                // A face is never read as another coordinate too, unlike the diagonal of a volume.
                type = x != z && y != z && ((instruction[0] & 31) != 0x10 || (cubes && z == 3)) ? TextureType::Cube : TextureType::ThreeD;
            if (type == TextureType::TwoD)
                return;
            if (types.size() <= resource)
                types.resize(resource + 1);
            types[resource] = type;
        });
        return types;
    }
    std::uint32_t sampledResources(const std::vector<std::uint32_t> &words)
    {
        std::uint32_t mask = 0;
        visitSamples(words, [&](unsigned resource, std::span<const std::uint32_t>) { mask |= resource < 32 ? 1u << resource : 0u; });
        return mask;
    }
    static FragmentShader lowerShader(const Program &program, std::span<const TextureType> resourceTypes, bool vertexStage,
                                      bool onlyColorZero = false, unsigned colorExport = 0, unsigned bufferWindow = 0,
                                      const UniformBufferWindows &bufferWindows = {}, const std::array<unsigned, 4> *streamStrides = nullptr,
                                      unsigned positionRegister = 32, bool scalarReference = false, std::span<const unsigned> colorSlots = {},
                                      unsigned frontFace = 0, unsigned linearInputs = 0)
    {
        FragmentShader result;
        result.scalarReference = scalarReference;
        result.exportsColor = false;
        result.constantRegisters = 0;
        LoweringConstants constants{result, {}, {}, {}};
        constants.indexLive = constants.instanceLive = vertexStage && !streamStrides;
        try {
            if (!program.valid || program.words.size() < 2 || colorExport >= 8 || (!onlyColorZero && colorExport) ||
                (!colorSlots.empty() && !onlyColorZero) || std::ranges::any_of(colorSlots, [](unsigned slot) { return slot >= 8; }))
                throw std::runtime_error("invalid shader structure");
            // Guest color slots this specialization writes.
            unsigned exportedSlots = colorSlots.empty() ? 1u << colorExport : 0u, writtenSlots = 0;
            for (const auto slot: colorSlots)
                exportedSlots |= 1u << slot;
            std::string body = "void main() {\n";
            if (streamStrides)
                body += "uint vertex=gl_GlobalInvocationID.x; if(vertex>=dispatch.count) return;\n"
                        "r[0][0]=uintBitsToFloat(dispatch.first+(dispatch.span!=0u ? vertex%dispatch.span : vertex));\n"
                        "r[0][3]=uintBitsToFloat(dispatch.span!=0u ? vertex/dispatch.span : 0u);\n";
            std::set<unsigned> cubeIndices, uniformBuffers;
            const auto layered = vertexStage ? std::bitset<256>{} : layeredResources(program.words);
            bool planarSamples = false;
            for (unsigned i = 0; i < 16; ++i)
                body += streamStrides
                                ? std::format("r[{}]={}u<dispatch.inputs ? attributes.values[vertex*dispatch.inputs+{}u] : vec4(0.0);\n", i + 1, i, i)
                        : vertexStage ? std::format("r[{}]=attributes[{}];\n", i + 1, i)
                                      : std::format("r[{}]=fragmentInput{};\n", i, i);
            if (!vertexStage && positionRegister < 32)
                body += std::format("r[{}]=gl_FragCoord;\n", positionRegister);
            // FRONT_FACE_ALL_BITS selects 0/1 integer bits; otherwise the sign tells the face (+1 front, -1 back).
            const bool writesFrontFace = !vertexStage && (frontFace & 0x100);
            const unsigned frontFaceRegister = (frontFace >> 12) & 31, frontFaceChannel = (frontFace >> 9) & 3;
            if (writesFrontFace)
                body += std::format("r[{}][{}]={};\n", frontFaceRegister, frontFaceChannel,
                                    frontFace & 0x800 ? "uintBitsToFloat(gl_FrontFacing ? 1u : 0u)" : "(gl_FrontFacing ? 1.0 : -1.0)");
            if (vertexStage)
                body += "vec4 position=vec4(0.0,0.0,0.0,1.0);\n";
            body += "vec4 pv=vec4(0.0); float ps=0.0; float exportAlpha=1.0;\nbool pred=true,laneActive=true,wroteOutput=false,killed=false; bool "
                    "activeStack[32]; uint "
                    "pc=0u;\n";
            bool exported = false, terminated = false, ignoredColorExports = false;
            bool terminalUnconditionalColor = false;
            unsigned colorInstructions = 0;
            bool scopedColorExport = false;
            bool varyingWholeQuadUsed = false, implicitSamples = false, comparisonSamples = false;
            bool maskedControl = false;
            bool rootMaskChanged = false;
            WholeQuadWrites wholeQuadWrites;
            std::map<unsigned, WholeQuadWrites> incomingWholeQuadWrites;
            UniformValues uniformValues(vertexStage);
            if (!vertexStage && positionRegister < 32)
                uniformValues.registers[positionRegister].fill(false);
            if (writesFrontFace)
                uniformValues.registers[frontFaceRegister][frontFaceChannel] = false;
            std::map<unsigned, UniformValues> incomingUniformValues;
            bool maskUniform = true, allActive = true;
            bool varyingControlSeen = false;
            std::array<bool, 32> uniformMaskStack{}, allActiveStack{};
            unsigned depth = 0;
            std::vector<unsigned> entryDepth;
            std::vector<std::pair<unsigned, unsigned>> jumpTargets;
            const auto &words = program.words;
            // Loops become GLSL loops around their body's pc-dispatch blocks. A lane that
            // breaks leaves the GLSL loop; one that continues jumps to LOOP_END. Lanes thus
            // diverge, so loop shaders keep every proof that needs quad lockstep disabled:
            // no whole-quad execution, no derivative LOD, no LOD queries (allActive=false).
            struct OpenLoop {
                    unsigned start, end, depth, index;
            };
            std::vector<OpenLoop> loops;
            std::vector<std::pair<unsigned, unsigned>> loopRanges, jumpEdges;
            bool hasLoops = false;
            const auto externalResults = externalResultReads(program);
            for (std::size_t cf = 0; cf + 1 < words.size(); cf += 2) {
                hasLoops |= !isAluClause(words[cf + 1]) && cfInst(words[cf + 1]) >= 4 && cfInst(words[cf + 1]) <= 9;
                if ((!isAluClause(words[cf + 1]) && cfEop(words[cf + 1])) || (!isAluClause(words[cf + 1]) && cfInst(words[cf + 1]) == CF_RETURN))
                    break;
            }
            // The jumps of a loop's CONTINUE need the pc dispatch.
            const bool fallThrough = !hasLoops && jumpsFallThrough(words);
            // R0.x holds the vertex index and R0.w the instance index until their first
            // unconditional overwrite. Look for them as sources in the code emitted since `begin`.
            std::size_t clauseStart = body.size();
            const auto noteIndexReads = [&](std::size_t begin) {
                const auto note = [&](std::string_view reg, bool live, bool &reads) {
                    for (auto at = body.find(reg, begin); live && at != std::string::npos; at = body.find(reg, at + reg.size()))
                        reads |= !std::string_view(body).substr(at + reg.size()).starts_with('=');
                };
                note("r[0][0]", constants.indexLive, result.readsVertexIndex);
                note("r[0][3]", constants.instanceLive, result.readsInstanceIndex);
            };
            // Fetches write R0 after reading their operands, already emitted by then.
            const auto fetched = [&](unsigned gpr, unsigned channel, std::size_t cf) {
                auto &live = channel ? constants.instanceLive : constants.indexLive;
                if (gpr || (channel && channel != 3) || !live || (depth ? !allActive : rootMaskChanged) ||
                    std::ranges::any_of(jumpTargets, [&](const auto &target) { return target.first > cf / 2; }))
                    return;
                noteIndexReads(clauseStart);
                live = false;
            };
            for (std::size_t cf = 0; cf + 1 < words.size(); cf += 2) {
                noteIndexReads(std::exchange(clauseStart, body.size()));
                const auto w0 = words[cf], w1 = words[cf + 1];
                if (const auto incoming = incomingWholeQuadWrites.find(cf / 2); incoming != incomingWholeQuadWrites.end())
                    wholeQuadWrites.merge(incoming->second);
                if (const auto incoming = incomingUniformValues.find(cf / 2); incoming != incomingUniformValues.end())
                    uniformValues.merge(incoming->second);
                entryDepth.push_back(depth);
                body += fallThrough ? std::string("{\n") : std::format("if(pc<={}u) {{\n", cf / 2);
                const auto push = [&] {
                    maskedControl = true;
                    if (depth == 32)
                        throw std::runtime_error("control-flow stack overflow");
                    uniformMaskStack[depth] = maskUniform;
                    allActiveStack[depth] = allActive;
                    body += std::format("activeStack[{}]=laneActive;\n", depth++);
                };
                const auto pop = [&](unsigned count) {
                    if (count > depth)
                        throw std::runtime_error("control-flow stack underflow");
                    if (count) {
                        depth -= count;
                        maskUniform = uniformMaskStack[depth];
                        allActive = allActiveStack[depth];
                        wholeQuadWrites.restore(depth);
                        body += std::format("laneActive=activeStack[{}];\n", depth);
                    }
                };
                if (isAluClause(w1)) {
                    const auto kind = cfAluInst(w1);
                    const bool wholeQuad = w1 & (1u << 30);
                    if (kind < 8 || kind == 12 || ((kind == 13 || kind == 14) && loops.empty()) || (kind == 15 && !depth) || (w0 >> 30) == 3 || (w1 & 3) == 3 ||
                        (vertexStage && wholeQuad) || (wholeQuad && (kind != 8 || !depth || hasLoops)))
                        throw std::runtime_error(std::format("unsupported ALU clause: cf={} kind={} uniform={} whole_quad={}", cf / 2, kind,
                                                             bool((w0 >> 30) || (w1 & 3)), bool(w1 & (1u << 30))));
                    constants.bank = {(w0 >> 22) & 15, (w0 >> 26) & 15};
                    constants.address = {(w1 >> 2) & 255, (w1 >> 10) & 255};
                    constants.mode = {(w0 >> 30) & 3, w1 & 3};
                    if (kind == 9)
                        push();
                    const auto key = (std::uint64_t(w0 & 0x3FFFFF) << 32) | (((w1 >> 18) & 127) + 1);
                    const auto it = program.clauses.find(key);
                    if (it == program.clauses.end())
                        throw std::runtime_error("missing ALU clause");
                    constants.addressValid.fill(false);
                    const bool clauseAllActive = allActive && std::none_of(jumpTargets.begin(), jumpTargets.end(),
                                                                           [&](const auto &target) { return target.first > cf / 2; });
                    // After any varying execute mask, keep this proof disabled:
                    // stack joins would need additional per-edge mask facts.
                    const bool clauseMaskUniform = maskUniform && !varyingControlSeen;
                    varyingWholeQuadUsed |= wholeQuad && !clauseMaskUniform;
                    if (kind == 13 || kind == 14)
                        body += "bool entered=laneActive;\n";
                    body += "if(laneActive) { ivec4 ar=ivec4(0);\n";
                    const auto liveResults = liveResultWrites(it->second, externalResults);
                    for (std::size_t groupIndex = 0; groupIndex < it->second.size(); ++groupIndex) {
                        const auto &group = it->second[groupIndex];
                        const bool noPendingJump =
                                std::none_of(jumpTargets.begin(), jumpTargets.end(), [&](const auto &target) { return target.first > cf / 2; });
                        const bool unconditional = depth == 0 && noPendingJump && !rootMaskChanged;
                        if (std::any_of(group.begin(), group.end(), [](const auto &in) { return in.isAddressWrite(); })) {
                            for (const auto &in: group) {
                                if (in.isAddressWrite() && (in.predSel || in.omod || in.clamp))
                                    throw std::runtime_error("unsupported predicated or modified address write");
                                for (unsigned operand = 0; operand < (in.op3 ? 3u : 2u); ++operand)
                                    if (in.src[operand].rel)
                                        throw std::runtime_error("address write and relative read share an ALU group");
                            }
                        }
                        const auto groupStart = body.size();
                        // Predicate and mask updates commit after the whole group; groups without any skip that.
                        const bool updatesControl =
                                std::any_of(group.begin(), group.end(), [](const auto &in) { return !in.op3 && (in.raw1 & 12u); });
                        body += updatesControl ? "{ bool nextPred=pred, nextActive=laneActive;\n" : "{\n";
                        const bool dotGroup = !group.empty() && !group[0].op3 && (group[0].op == OP2_DOT4 || group[0].op == OP2_DOT4_IEEE);
                        const bool cubeGroup = std::any_of(group.begin(), group.end(), [](const auto &in) { return !in.op3 && in.op == OP2_CUBE; });
                        if (cubeGroup) {
                            if (!isCanonicalCubeGroup(group))
                                throw std::runtime_error("unsupported CUBE group layout");
                            body += std::format("vec4 cubeValue=cubeReference({},{},{});\n", source(group[1].src[1], group[1], constants),
                                                source(group[0].src[1], group[0], constants), source(group[0].src[0], group[0], constants));
                        }
                        if (dotGroup) {
                            if (group.size() < 4 || group.size() > 5)
                                throw std::runtime_error("incomplete DOT4 reduction");
                            body += "precise float dotValue=0.0;\n";
                            for (unsigned i = 0; i < 4; ++i) {
                                const auto &slot = group[i];
                                if (slot.op3 || slot.scalarSlot || slot.op != group[0].op || slot.dstChan != i || slot.predSel != group[0].predSel ||
                                    (slot.raw1 & 12u))
                                    throw std::runtime_error("unsupported DOT4 group layout");
                                body += std::format("dotValue=dotValue+({}*{});\n", source(slot.src[0], slot, constants),
                                                    source(slot.src[1], slot, constants));
                            }
                            if (group.size() == 5 &&
                                (!group[4].scalarSlot || (!group[4].op3 && (group[4].op == OP2_DOT4 || group[4].op == OP2_DOT4_IEEE))))
                                throw std::runtime_error("unsupported DOT4 scalar slot");
                        } else if (std::any_of(group.begin(), group.end(),
                                               [](const auto &in) { return !in.op3 && (in.op == OP2_DOT4 || in.op == OP2_DOT4_IEEE); }))
                            throw std::runtime_error("DOT4 must start its vector group");

                        std::array<bool, 5> uniformResults{};
                        const bool groupPredicateUniform = uniformValues.predicate;
                        bool nextPredicateUniform = groupPredicateUniform, nextMaskUniform = maskUniform, nextAllActive = allActive;
                        bool dotUniform = true;
                        if (dotGroup || cubeGroup)
                            for (unsigned i = 0; i < 4; ++i)
                                dotUniform &= uniformValues.read(group[i].src[0]) && uniformValues.read(group[i].src[1]);
                        for (unsigned i = 0; i < group.size(); ++i) {
                            const auto &in = group[i];
                            uniformResults[i] = !(dotGroup || cubeGroup) || in.scalarSlot
                                                        ? uniformValues.read(in.src[0]) && uniformValues.read(in.src[1]) &&
                                                                  (!in.op3 || uniformValues.read(in.src[2]))
                                                        : dotUniform;
                            if (wholeQuad && !in.op3 && (in.raw1 & 12u))
                                throw std::runtime_error("whole-quad ALU mask updates require quad execution");
                            for (unsigned operand = 0; operand < (in.op3 ? 3u : 2u); ++operand)
                                wholeQuadWrites.read(in.src[operand], depth);
                            if (predicated(in))
                                body += std::format("bool e{}={};\n", i, in.predSel == 2 ? "!pred" : "pred");
                            const auto condition = predicateCondition(in, constants);
                            if (!condition.empty())
                                body += std::format("bool p{}={};\n", i, condition);
                            auto value = expression(in, constants);
                            if (in.omod)
                                value = std::format("({}{}", value, in.omod == 1 ? " * 2.0)" : in.omod == 2 ? " * 4.0)" : " * 0.5)");
                            if (in.clamp)
                                value = std::format("clampReference({})", value);
                            body += std::format("precise float t{} = {};\n", i, value);
                        }
                        noteIndexReads(groupStart);
                        // All sources read the pre-group state. Commit only after every RHS.
                        for (unsigned i = 0; i < group.size(); ++i) {
                            const auto &in = group[i];
                            // A pushed region whose lanes are all still active overwrites it as well.
                            if ((unconditional || (allActive && noPendingJump)) && !in.predSel && in.writeMask && !in.dstGpr &&
                                (!in.dstChan || in.dstChan == 3))
                                (in.dstChan ? constants.instanceLive : constants.indexLive) = false;
                            wholeQuadWrites.write(in, depth, !scalarReference && wholeQuad && !clauseMaskUniform, unconditional);
                            uniformValues.write(in, uniformResults[i], clauseAllActive, clauseMaskUniform && (!in.predSel || groupPredicateUniform));
                            if (!in.op3 && (in.raw1 & 8u))
                                nextPredicateUniform = clauseAllActive && !in.predSel
                                                               ? uniformResults[i]
                                                               : nextPredicateUniform && uniformResults[i] && clauseMaskUniform &&
                                                                         (!in.predSel || groupPredicateUniform);
                            if (!in.op3 && (in.raw1 & 4u)) {
                                nextMaskUniform = nextMaskUniform && uniformResults[i] && (!in.predSel || groupPredicateUniform);
                                nextAllActive = false;
                            }
                            if (predicated(in))
                                body += std::format("if(e{}) {{\n", i);
                            if (!in.op3 && (in.raw1 & 8u))
                                body += std::format("nextPred=p{};\n", i);
                            if (!in.op3 && (in.raw1 & 4u))
                                maskedControl = true;
                            if (!in.op3 && (in.raw1 & 4u) && depth == 0)
                                rootMaskChanged = true;
                            if (!in.op3 && (in.raw1 & 4u))
                                body += std::format("nextActive=p{};\n", i);
                            if (in.writeMask)
                                body += std::format("r[{}][{}]=t{};\n", in.dstGpr, in.dstChan, i);
                            if (in.isKill()) {
                                if (vertexStage)
                                    throw std::runtime_error("pixel kill in a vertex program");
                                // Discard at the end so helper lanes keep feeding derivatives.
                                body += std::format("if(floatBitsToUint(t{})!=0u) killed=true;\n", i);
                                result.kills = true;
                            }
                            if (in.isAddressWrite()) {
                                body += std::format("ar[{}]=floatBitsToInt(t{});\n", in.dstChan, i);
                                constants.addressValid[in.dstChan] = true;
                            }
                            if (liveResults[groupIndex][resultSlot(in)])
                                body += in.scalarSlot ? std::format("ps=t{};\n", i) : std::format("pv[{}]=t{};\n", in.dstChan, i);
                            if (predicated(in))
                                body += "}\n";
                        }
                        uniformValues.predicate = nextPredicateUniform;
                        maskUniform = nextMaskUniform;
                        varyingControlSeen |= !maskUniform;
                        allActive = nextAllActive;
                        body += updatesControl ? "pred=nextPred; laneActive=nextActive; }\n" : "}\n";
                    }
                    body += "}\n";
                    // ALU_CONTINUE/ALU_BREAK stand for PUSH, ALU, ELSE, CONTINUE/BREAK, POP: the
                    // lanes the clause's predicate turned off leave the iteration or the loop.
                    if (kind == 13)
                        body += std::format("if(entered&&!laneActive) {{ laneActive=true; pc={}u; }}\n", loops.back().end);
                    if (kind == 14)
                        body += "if(entered&&!laneActive) break;\n";
                    if (kind == 10)
                        pop(1);
                    if (kind == 11)
                        pop(2);
                    if (kind == 15) {
                        wholeQuadWrites.restore(depth - 1);
                        maskUniform = maskUniform && uniformMaskStack[depth - 1];
                        allActive = false;
                        body += std::format("laneActive=activeStack[{}]&&!laneActive;\n", depth - 1);
                    }
                    body += "}\n";
                    continue;
                }
                const auto op = cfInst(w1);
                if (op == CF_TEX || (vertexStage && (op == CF_VTX || op == CF_VTX_TC))) {
                    body += "if(laneActive) {\n";
                    // Whole-quad TEX and non-ACTIVE clause conditions remain rejected.
                    constexpr auto texCfMask = (7u << 10) | (1u << 19) | (1u << 21) | (1u << 22) | (127u << 23) | (1u << 31);
                    if (w1 & ~texCfMask)
                        throw std::runtime_error("unsupported texture clause flags");
                    const auto count = (((w1 >> 10) & 7) | ((w1 >> 16) & 8)) + 1;
                    for (unsigned i = 0; i < count; ++i) {
                        const auto off = std::uint64_t(w0) * 2 + std::uint64_t(i) * 4;
                        if (off + 3 >= words.size())
                            throw std::runtime_error("truncated texture clause");
                        const auto t0 = words[off], t1 = words[off + 1], t2 = words[off + 2];
                        // SAMPLE_LB with zero bias is SAMPLE. tex1Mask below rejects nonzero bias.
                        const auto texOp = !vertexStage && (t0 & 31) == 0x12 ? 0x10u : t0 & 31;
                        if (texOp == 0) {
                            const auto instruction = decodeUniformBufferFetch(t0, t1, t2);
                            if (!instruction)
                                throw std::runtime_error("unsupported uniform buffer fetch flags");
                            const auto &f = *instruction;
                            uniformBuffers.insert(f.bank);
                            wholeQuadWrites.read({f.source, f.channel, false, false, false}, depth);
                            body += std::format("{{ vec4 fetched=fetchBuffer{}(floatBitsToUint(r[{}][{}]),{}u);\n", f.bank, f.source, f.channel,
                                                f.offset);
                            for (unsigned c = 0; c < 4; ++c)
                                if (f.selectors[c] != 7) {
                                    uniformValues.registers[f.destination][c] = false;
                                    wholeQuadWrites.textureWrite(f.destination, c, depth, false, !rootMaskChanged && jumpTargets.empty());
                                    fetched(f.destination, c, cf);
                                    body += std::format("r[{}][{}]={};\n", f.destination, c, select("fetched", f.selectors[c]));
                                }
                            body += "}\n";
                            continue;
                        }
                        if (streamStrides)
                            throw std::runtime_error("stream output texture sampling requires reference execution");
                        if (vertexStage && texOp == 0x04) { // GET_TEXTURE_RESINFO: size of an integer level.
                            constexpr auto infoMask = 31u | (255u << 8) | (127u << 16);
                            constexpr auto resultMask = 127u | (0xFFFu << 9) | (15u << 28);
                            const unsigned resource = (t0 >> 8) & 255, sampler = (t2 >> 15) & 31;
                            if ((t0 & ~infoMask) || (t1 & ~resultMask) || (t1 & 0x30000000) != 0x30000000 || (t2 & 0x7FFF) ||
                                (resource < resourceTypes.size() && baseType(resourceTypes[resource]) != TextureType::TwoD))
                                throw std::runtime_error(std::format("unsupported texture size query words={:08X},{:08X},{:08X}", t0, t1, t2));
                            auto query = std::find_if(result.textures.begin(), result.textures.end(), [&](const auto &b) { return b.resource == resource; });
                            if (query == result.textures.end())
                                query = result.textures.insert(query, {resource, sampler, unsigned(result.textures.size() + 1), TextureType::TwoD,
                                                                       resource < resourceTypes.size() && isSrgb(resourceTypes[resource])});
                            query->sizeQuery = true;
                            body += std::format("{{ uint level=floatBitsToUint({}); uint levels=uint(u.sampling[{}].w); "
                                                "uvec2 size=level<levels ? max(uvec2(textureSize(tex{},0))>>min(level,31u),uvec2(1u)) : uvec2(0u); "
                                                "vec4 info=uintBitsToFloat(uvec4(size,1u,levels));\n",
                                                select(std::format("r[{}]", (t0 >> 16) & 127), (t2 >> 20) & 7), query->binding - 1, query->binding);
                            for (unsigned c = 0; c < 4; ++c)
                                if (const auto selector = (t1 >> (9 + c * 3)) & 7; selector != 7) {
                                    uniformValues.registers[t1 & 127][c] = false;
                                    fetched(t1 & 127, c, cf);
                                    body += std::format("r[{}][{}]={};\n", t1 & 127, c, select("info", selector));
                                }
                            body += "}\n";
                            continue;
                        }
                        if (vertexStage && texOp != 0x13 && texOp != 0x11 && texOp != 0x10 && texOp != 0x1B && texOp != 0x0F)
                            throw std::runtime_error(std::format("unsupported vertex texture opcode {:#x} words={:08X},{:08X},{:08X}", texOp, t0, t1, t2));
                        constexpr auto tex0Mask = 31u | (255u << 8) | (127u << 16);
                        constexpr auto tex1Mask = 127u | (0xFFFu << 9) | (15u << 28);
                        if (texOp == 0x0E) { // SET_CUBEMAP_INDEX: per-resource array selector, no GPR write.
                            const auto selector = (t2 >> 20) & 7;
                            if ((t0 & ~tex0Mask) || t1 != 0x001FFE00u || (t2 & 0xFFFFFu) || selector > 5)
                                throw std::runtime_error("unsupported cube index instruction flags");
                            const auto resource = (t0 >> 8) & 255;
                            cubeIndices.insert(resource);
                            if (selector < 4)
                                wholeQuadWrites.read({(t0 >> 16) & 127, selector, false, false, false}, depth);
                            body += std::format("cubeIndex{}={};\n", resource, select(std::format("r[{}]", (t0 >> 16) & 127), selector));
                            continue;
                        }
                        // TEX has three instruction words in a four-word slot. The
                        // final word is padding, not additional instruction flags.
                        // 0x18/0x1B: SAMPLE_C/SAMPLE_C_LZ depth comparison against src.w.
                        const bool compare = texOp == 0x18 || texOp == 0x1B;
                        comparisonSamples |= compare;
                        // 0x06: GET_COMP_TEX_LOD.
                        const bool lodQuery = texOp == 0x06;
                        // Texel offsets (5-bit signed, one fraction bit) apply at the level the LOD selects.
                        const bool texelOffsets = (t2 & 0x7FFF) != 0;
                        // FETCH_WHOLE_QUAD (bit 7) also fetches for the pixels of a quad its triangle does not
                        // cover, so the result has derivatives. Helper invocations always sample here: the bit
                        // changes nothing while every lane is active. Under a condition it may write the lanes
                        // masked off as well, which follows the rules of whole-quad ALU.
                        const bool everyLane = allActive && !rootMaskChanged &&
                                               std::none_of(jumpTargets.begin(), jumpTargets.end(),
                                                            [&](const auto &target) { return target.first > cf / 2; });
                        const bool maskVaries = !maskUniform || varyingControlSeen;
                        const bool varyingQuad = (t0 & 1u << 7) && !everyLane && maskVaries;
                        const bool quadSupported = !vertexStage && (everyLane || (depth && !hasLoops));
                        const auto fetchMask = tex0Mask | (quadSupported ? 1u << 7 : 0u);
                        if ((texOp != 0x0F && texOp != 0x10 && texOp != 0x11 && texOp != 0x13 && !compare && !lodQuery) || (t0 & ~fetchMask) ||
                            (t1 & ~tex1Mask) || (t1 & 0x30000000) != 0x30000000 ||
                            (texelOffsets && (vertexStage || (texOp != 0x10 && texOp != 0x11 && texOp != 0x13))))
                            throw std::runtime_error(std::format("unsupported texture instruction: cf={} slot={} op={} words={:08X},{:08X},{:08X}",
                                                                 cf / 2, i, texOp, t0, t1, t2));
                        varyingWholeQuadUsed |= varyingQuad;
                        if (texOp == 0x10 || texOp == 0x0F || texOp == 0x18)
                            result.requiresBaseLevelOnly = true;
                        if (texOp == 0x0F)
                            result.usesGather = true;
                        const bool explicitLod = texOp == 0x11 || texOp == 0x13 || texOp == 0x1B;
                        implicitSamples |= !explicitLod; // SAMPLE/gather/SAMPLE_C; the _LZ forms are explicit.
                        const unsigned resource = (t0 >> 8) & 255, sampler = (t2 >> 15) & 31;
                        auto binding = std::find_if(result.textures.begin(), result.textures.end(),
                                                    [&](const auto &b) { return b.resource == resource && b.sampler == sampler; });
                        if (binding == result.textures.end()) {
                            const auto declared = resource < resourceTypes.size() ? resourceTypes[resource] : TextureType::TwoD;
                            const auto type = baseType(declared);
                            if (type != TextureType::TwoD && type != TextureType::TwoDArray && type != TextureType::ThreeD &&
                                type != TextureType::Cube)
                                throw std::runtime_error("unsupported texture resource type");
                            result.textures.push_back({resource, sampler, unsigned(result.textures.size() + 1), type, isSrgb(declared)});
                            result.textures.back().planarPath =
                                    layered[resource] && (type == TextureType::TwoD || type == TextureType::TwoDArray);
                            binding = result.textures.end() - 1;
                        }
                        // The host only takes whole offsets where it computes the level: others sample the base level.
                        const bool wholeOffsets = !(t2 & 0x421);
                        const bool wholeQuadLod =
                                !vertexStage && !scalarReference && texOp == 0x10 && allActive && !varyingWholeQuadUsed && wholeOffsets &&
                                std::none_of(jumpTargets.begin(), jumpTargets.end(), [&](const auto &target) { return target.first > cf / 2; });
                        const bool derivativeLod = wholeQuadLod && binding->type == TextureType::TwoD;
                        binding->gather |= texOp == 0x0F;
                        binding->comparison |= compare;
                        binding->derivativeLod |= derivativeLod;
                        binding->implicitLod |= !explicitLod;
                        binding->explicitLod |= texOp == 0x11;
                        if (compare && binding->type != TextureType::TwoD && binding->type != TextureType::TwoDArray)
                            throw std::runtime_error("cube/3D depth-compare sampling not yet supported");
                        const auto reg = std::format("r[{}]", (t0 >> 16) & 127);
                        for (unsigned c = 0; c < 4; ++c) {
                            const auto selector = (t2 >> (20 + c * 3)) & 7;
                            if (selector < 4)
                                wholeQuadWrites.read({(t0 >> 16) & 127, selector, false, false, false}, depth);
                        }
                        auto coords = std::format("{},{}", select(reg, (t2 >> 20) & 7), select(reg, (t2 >> 23) & 7));
                        const bool planarPath = binding->planarPath;
                        const bool array = planarPath || binding->type == TextureType::TwoDArray;
                        const bool volume = binding->type == TextureType::ThreeD;
                        const bool cube = binding->type == TextureType::Cube;
                        const auto lod = texOp == 0x11 ? select(reg, (t2 >> 29) & 7) : "0.0";
                        if (cube && (compare || texOp == 0x0F))
                            throw std::runtime_error("cube gather/depth-compare sampling not yet supported");
                        if (volume && (compare || texOp == 0x0F || texOp == 0x11))
                            throw std::runtime_error("3D gather/depth-compare/mip sampling not yet supported");
                        if (texelOffsets && (cube || volume))
                            throw std::runtime_error("cube/3D texel offsets not yet supported");
                        const auto texelOffset = [&](unsigned shift) { return float(std::int32_t(((t2 >> shift) & 31u) << 27) >> 27) * .5f; };
                        const auto unmoved = coords;
                        if (texelOffsets)
                            coords = std::format(
                                    "offsetTexelsReference(vec2({}),vec2({:.1f},{:.1f}),textureSize(tex{},{}).xy)", coords, texelOffset(0),
                                    texelOffset(5), binding->binding,
                                    texOp == 0x11 ? std::format("offsetLevelReference({},textureQueryLevels(tex{}))", lod, binding->binding) : "0");
                        const auto planar = coords;
                        const auto isPlanar = std::format("(int(u.sampling[{}].z)&{})!=0", binding->binding - 1, kPlanarTexture);
                        // A planar surface has one layer, whatever the program asks for.
                        const auto layer = planarPath ? std::format("({} ? 0.0 : {})", isPlanar, select(reg, (t2 >> 26) & 7))
                                                      : select(reg, (t2 >> 26) & 7);
                        if (volume)
                            coords += std::format(",{}", select(reg, (t2 >> 26) & 7));
                        if (array)
                            coords += std::format(",arrayLayerReference({}{},textureSize(tex{},0).z)", layer,
                                                  texelOffset(10) != 0 ? std::format("+({:.1f})", texelOffset(10)) : "", binding->binding);
                        if (lodQuery) {
                            // x: the computed LOD relative to the base level, before clamping; y: the
                            // level it selects (GLSL's textureQueryLod returns them in the other order).
                            // Implicit derivatives need the whole quad to reach the query: every lane
                            // active (no open stack region or root mask update) and no forward jump
                            // pending past this clause. Registers written under an earlier mask differ
                            // per lane exactly as on the GPU, whose derivatives read all four lanes.
                            // Cube faces are addressed by (s, t, face) like samples: the direction
                            // rebuilt with a unit major axis has face-coordinate derivatives equal to
                            // s and t's.
                            if (depth || !allActive ||
                                std::any_of(jumpTargets.begin(), jumpTargets.end(), [&](const auto &target) { return target.first > cf / 2; }))
                                throw std::runtime_error("LOD query under a varying execute mask");
                            const auto point = cube     ? std::format("cubeDirectionReference(vec3({},{}))", planar, select(reg, (t2 >> 26) & 7))
                                               : volume ? std::format("vec3({})", coords)
                                                        : std::format("vec2({})", planar);
                            body += std::format("{{ vec2 lod=textureQueryLod(tex{},{}); vec4 sampled=vec4(lod.y,lod.x,0.0,0.0);\n", binding->binding,
                                                point);
                        } else if (cube) {
                            cubeIndices.insert(resource);
                            body += std::format("{{ vec3 coord=vec3({},{}); vec4 sampled; "
                                                "if(any(isnan(coord))||any(isinf(coord))||coord.z<0.0||coord.z>=6.0||isnan({})||isinf({})||isnan("
                                                "cubeIndex{})||isinf(cubeIndex{})) "
                                                "sampled=u.borders[{}]; else "
                                                "sampled=textureLod(tex{},vec4(cubeDirectionReference(coord),arrayLayerReference(cubeIndex{},"
                                                "textureSize(tex{},0).z)),{});\n",
                                                coords, select(reg, (t2 >> 26) & 7), lod, lod, resource, resource, binding->binding - 1,
                                                binding->binding, resource, binding->binding, lod);
                        } else if (texOp == 0x0F) {
                            // Validate all source selectors consistently with the interpreter.
                            for (unsigned c = 0; c < 4; ++c)
                                select(reg, (t2 >> (20 + c * 3)) & 7);
                            // Test exponent bits before clamping the layer. Metal fast math
                            // can fold isnan/isinf away even when the input is non-finite.
                            const auto raw = array ? std::format("{},{}", planar, layer) : planar;
                            const unsigned n = array ? 3 : 2;
                            body += std::format("{{ vec{} coord=vec{}({}); vec4 sampled; "
                                                "if(any(equal(floatBitsToUint(coord)&uvec{}(0x7f800000u),uvec{}(0x7f800000u)))) "
                                                "sampled=vec4(u.borders[{}].r); "
                                                "else sampled=textureGather(tex{},vec{}({}),0);\n",
                                                n, n, raw, n, n, binding->binding - 1, binding->binding, n, coords);
                        } else if (compare) {
                            // Compare each shadow-map tap before filtering (PCF). Filtering
                            // depths first invents occluders at discontinuities. A single
                            // gather keeps the four comparisons in one texture operation.
                            body += std::format(
                                    "{{ float reference={}; vec{} coord=vec{}({}); vec4 state=u.sampling[{}]; vec4 sampled; "
                                    "if(any(isnan(coord))||any(isinf(coord))) "
                                    "sampled=vec4(compareDepthReference(vec4(u.borders[{}].r),reference,int(state.w)).x); "
                                    "else if((int(state.z)&1)!=0) {{ "
                                    "vec4 taps=textureGather(tex{},coord,0); "
                                    "vec4 passed=compareDepthReference(taps,reference,int(state.w)); "
                                    "vec2 fraction=fract(coord.xy*vec2(textureSize(tex{},0).xy)-vec2(0.5)); "
                                    "sampled=vec4(mix(mix(passed.w,passed.z,fraction.x),mix(passed.x,passed.y,fraction.x),fraction.y)); "
                                    "}} else sampled=vec4(compareDepthReference(vec4(textureLod(tex{},coord,0.0).r),reference,int(state.w)).x);\n",
                                    select(reg, (t2 >> 29) & 7), array ? 3 : 2, array ? 3 : 2, coords, binding->binding - 1, binding->binding - 1,
                                    binding->binding, binding->binding, binding->binding);
                        } else if (!volume) {
                            // The program tells whether it samples layers, not what the draw binds: such a
                            // shader holds both paths, and each draw takes the one of its surface.
                            const auto layers =
                                    !array            ? std::string{}
                                    : texOp == 0x11 ? std::format("sampled=textureLod(tex{},vec3({}),{});\n", binding->binding, coords, lod)
                                                    : std::format("vec3 originalCoord=vec3({},{},{}); "
                                                                  "if(any(equal(floatBitsToUint(originalCoord)&uvec3(0x7f800000u),uvec3(0x7f800000u)))) "
                                                                  "sampled=u.borders[{}]; "
                                                                  "else sampled=sampleArrayReference(tex{},vec3({}),u.sampling[{}]);\n",
                                                                  select(reg, (t2 >> 20) & 7), select(reg, (t2 >> 23) & 7),
                                                                  select(reg, (t2 >> 26) & 7), binding->binding - 1, binding->binding, coords,
                                                                  binding->binding - 1);
                            std::string surface;
                            if (!array || planarPath) {
                                binding->borderSample |= binding->type == TextureType::TwoD;
                                planarSamples |= planarPath;
                                const auto point = [&](const std::string &uv) { return planarPath ? std::format("vec3({},0.0)", uv) : uv; };
                                const auto normal = wholeQuadLod && texelOffsets
                                                            ? std::format("textureOffset(tex{},{},ivec2({},{}))", binding->binding,
                                                                          point(std::format("vec2({})", unmoved)), int(texelOffset(0)),
                                                                          int(texelOffset(5)))
                                                    : wholeQuadLod ? std::format("texture(tex{},{})", binding->binding, point("uv"))
                                                                   : std::format("textureLod(tex{},{},{})", binding->binding, point("uv"), lod);
                                surface = std::format("vec2 uv=vec2({}); if(u.sampling[{}].w<0.0) "
                                                      "sampled=sampleBorderReference(tex{},uv,u.borders[{}],u.sampling[{}].z); else sampled={};\n",
                                                      planar, binding->binding - 1, binding->binding, binding->binding - 1, binding->binding - 1,
                                                      normal);
                            }
                            body += planarPath ? std::format("{{ vec4 sampled; if({}) {{ {}}} else {{ {}}}\n", isPlanar, surface, layers)
                                               : std::format("{{ vec4 sampled; {}", array ? layers : surface);
                        } else {
                            body += std::format("{{ vec4 sampled=textureLod(tex{},vec3({}),{});\n", binding->binding, coords, lod);
                        }
                        // sRGB resources decode texel colour, not depth comparisons or LOD queries;
                        // a gather returns four red values.
                        // Whether the bound texels are sRGB depends on the draw, not on the program.
                        if (!compare && !lodQuery && (!vertexStage || binding->srgb))
                            body += (vertexStage ? std::string{}
                                                 : std::format("if((int(u.sampling[{}].z)&{})!=0) ", binding->binding - 1, kSrgbTexture)) +
                                    (texOp == 0x0F ? "sampled=srgbToLinear4(sampled);\n" : "sampled.rgb=srgbToLinear(sampled.rgb);\n");
                        for (unsigned c = 0; c < 4; ++c) {
                            const auto selector = (t1 >> (9 + c * 3)) & 7;
                            if (selector != 7) {
                                uniformValues.registers[t1 & 127][c] = false;
                                fetched(t1 & 127, c, cf);
                                body += std::format("r[{}][{}]={};\n", t1 & 127, c, select("sampled", selector));
                                wholeQuadWrites.textureWrite(t1 & 127, c, depth, !scalarReference && varyingQuad,
                                                             !rootMaskChanged &&
                                                                     std::none_of(jumpTargets.begin(), jumpTargets.end(),
                                                                                  [&](const auto &target) { return target.first > cf / 2; }));
                            }
                        }
                        body += "}\n";
                    }
                    body += "}\n";
                } else if (streamStrides && op >= 0x20 && op <= 0x23) {
                    const auto buffer = op - 0x20, offset = w0 & 0x1FFF;
                    constexpr unsigned word0Mask = 0x1FFFu | (127u << 15);
                    constexpr unsigned word1Mask = 3u | (15u << 12) | (1u << 21) | (1u << 22) | (127u << 23) | (1u << 31);
                    if ((w0 & ~word0Mask) || (w1 & ~word1Mask) || !(*streamStrides)[buffer] || ((*streamStrides)[buffer] & 3))
                        throw std::runtime_error("unsupported stream output addressing or stride");
                    const auto mask = ((w1 >> 12) & 15) & ((1u << ((w1 & 0xFFF) + 1)) - 1);
                    for (unsigned c = 0; c < 4; ++c)
                        if (mask & (1u << c)) {
                            if ((std::uint64_t(offset) + c + 1) * 4 > (*streamStrides)[buffer])
                                throw std::runtime_error("stream output exceeds vertex stride");
                            body += std::format("outputData.values[dispatch.offsets[{}]+vertex*{}u+{}u]=floatBitsToUint(r[{}][{}]);\n", buffer,
                                                (*streamStrides)[buffer] / 4, offset + c, (w0 >> 15) & 127, c);
                        }
                    // An active export also advances its stream when every
                    // component is masked. Preserve that buffer's offset state.
                    result.streamBufferMask |= 1u << buffer;
                    exported = true;
                } else if (vertexStage && op >= 0x20 && op <= 0x23) {
                    // MEM_STREAM while rasterizing: stream output is off, or a separate pass did these writes.
                } else if (op == CF_EXP || op == CF_EXP_DONE) {
                    if (!loops.empty())
                        throw std::runtime_error("export inside a loop");
                    if (vertexStage) {
                        const auto target = w0 & 0x1FFF, type = (w0 >> 13) & 3;
                        constexpr auto word0Mask = 0x1FFFu | (3u << 13) | (127u << 15);
                        constexpr auto word1Mask = 0xFFFu | (1u << 21) | (1u << 22) | (127u << 23) | (1u << 31);
                        if ((w0 & ~word0Mask) || (w1 & ~word1Mask) || !((type == 1 && target == 60) || (type == 2 && target < 32)))
                            throw std::runtime_error("unsupported vertex export addressing or target");
                        const auto reg = std::format("r[{}]", (w0 >> 15) & 127);
                        const auto dst = type == 1 ? std::string("position") : std::format("param{}", target);
                        bool writesComponent = false;
                        body += "if(laneActive) {\n";
                        for (unsigned channel = 0; channel < 4; ++channel) {
                            const auto selector = (w1 >> (channel * 3)) & 7;
                            if (selector != 7) {
                                body += std::format("{}[{}]={};\n", dst, channel, select(reg, selector));
                                writesComponent = true;
                            }
                        }
                        if (writesComponent) {
                            if (type == 1) {
                                body += "wroteOutput=true;\n";
                                exported = true;
                            } else
                                result.parameterMask |= 1u << target;
                        }
                        body += "}\n";
                    } else {
                        const auto target = w0 & 0x1FFF;
                        const bool depthExport = target == 61;
                        const auto burst = ((w1 >> 17) & 15) + 1;
                        const auto export1Mask =
                                0xFFFu | (1u << 21) | (1u << 22) | (127u << 23) | (1u << 31) | (onlyColorZero && !depthExport ? 15u << 17 : 0u);
                        const unsigned slots = depthExport || target >= 8 ? 0u : (((1u << burst) - 1) << target) & exportedSlots;
                        const bool selected = slots != 0;
                        const bool ignored = onlyColorZero && target < 8 && !selected;
                        colorInstructions += !depthExport;
                        scopedColorExport |= !depthExport && depth != 0;
                        ignoredColorExports |= ignored || (onlyColorZero && !depthExport && (burst > 1 || exportedSlots != 1));
                        if ((target != 0 && !depthExport && !ignored && !onlyColorZero) || (!depthExport && onlyColorZero && target + burst > 8) ||
                            (!ignored && (depthExport ? result.writesDepth : (writtenSlots & slots) != 0)) || (w0 & ~(0x1FFFu | (127u << 15))) ||
                            (w1 & ~export1Mask) || (depthExport && ((w1 & 7) == 7 || ((w1 >> 3) & 0x1FF) != 0x1FF)))
                            throw std::runtime_error(std::format(
                                    "unsupported export target, addressing or burst: cf={} type={} base={} repeated={} words={:08X},{:08X}", cf / 2,
                                    (w0 >> 13) & 3, w0 & 0x1FFF, exported, w0, w1));
                        // The fixed-function alpha test reads export 0's alpha even when another
                        // export is the one this specialization writes.
                        if (!depthExport && target == 0) {
                            const auto base = (w0 >> 15) & 127, selector = (w1 >> 9) & 7;
                            if (selector < 4)
                                wholeQuadWrites.read({base, selector, false, false, false}, depth);
                            body += std::format("if(laneActive) {{ exportAlpha={}; }}\n", select(std::format("r[{}]", base), selector));
                        }
                        for (unsigned remaining = ignored ? 0u : depthExport ? 1u : slots; remaining; remaining &= remaining - 1) {
                            const auto slot = unsigned(std::countr_zero(remaining));
                            const auto gpr = ((w0 >> 15) & 127) + (depthExport ? 0 : slot - target);
                            if (gpr >= 128)
                                throw std::runtime_error("color export register out of range");
                            const auto reg = std::format("r[{}]", gpr);
                            for (unsigned c = 0; c < 4; ++c) {
                                const auto selector = (w1 >> (c * 3)) & 7;
                                if (selector < 4)
                                    wholeQuadWrites.read({gpr, selector, false, false, false}, depth);
                            }
                            if (depthExport) {
                                body += std::format("if(laneActive) {{ gl_FragDepth=clampReference({}); wroteOutput=true; }}\n", select(reg, w1 & 7));
                                result.writesDepth = true;
                            } else {
                                const auto location = colorSlots.empty() ? 0 : std::ranges::find(colorSlots, slot) - colorSlots.begin();
                                body += std::format("if(laneActive) {{ color{}=vec4({},{},{},{}); wroteOutput=true; }}\n",
                                                    location ? std::to_string(location) : std::string{}, select(reg, w1 & 7),
                                                    select(reg, (w1 >> 3) & 7), select(reg, (w1 >> 6) & 7), select(reg, (w1 >> 9) & 7));
                                writtenSlots |= 1u << slot;
                                result.exportsColor = true;
                                // With no jumps and no root-mask updates, balanced
                                // PUSH/POP regions restore every lane before this
                                // terminal export, even if their arithmetic was masked.
                                terminalUnconditionalColor = cfEop(w1) && !depth && !rootMaskChanged && jumpTargets.empty();
                            }
                            exported = true;
                        }
                    }
                } else if (op == 0x0A || op == 0x0B || op == 0x0D || op == 0x0E) {
                    // VALID_PIXEL_MODE is equivalent here: kill/demote are not supported.
                    constexpr auto mask = 7u | (1u << 22) | (127u << 23) | (1u << 31);
                    if (w1 & ~mask)
                        throw std::runtime_error("unsupported conditional control-flow flags");
                    const auto count = w1 & 7u;
                    if (op == 0x0A || op == 0x0D) {
                        if (w0 <= cf / 2 || count > depth)
                            throw std::runtime_error("unsupported backward jump or stack pop");
                        jumpTargets.emplace_back(w0, depth - count);
                        jumpEdges.emplace_back(cf / 2, w0);
                        // A conditional jump restores the mask only on its taken
                        // edge. Poisoning the fall-through here wrongly rejects
                        // values still confined to that branch's original mask.
                        auto takenWrites = wholeQuadWrites;
                        takenWrites.restore(depth - count);
                        incomingWholeQuadWrites[w0].merge(takenWrites);
                        if (const auto incoming = incomingUniformValues.find(w0); incoming != incomingUniformValues.end())
                            incoming->second.merge(uniformValues);
                        else
                            incomingUniformValues.emplace(w0, uniformValues);
                        if (op == 0x0D && !depth)
                            throw std::runtime_error("ELSE without stack entry");
                        if (op == 0x0D) {
                            wholeQuadWrites.restore(depth - 1);
                            maskUniform = maskUniform && uniformMaskStack[depth - 1];
                            allActive = false;
                        }
                        if (fallThrough) {
                            if (op == 0x0D)
                                body += std::format("laneActive=activeStack[{}]&&!laneActive;\n", depth - 1);
                        } else {
                            body += op == 0x0A ? "if(!laneActive) {\n" : "if(laneActive) {\n";
                            if (count)
                                body += std::format("laneActive=activeStack[{}];\n", depth - count);
                            body += std::format("pc={}u;\n}}", w0);
                            if (op == 0x0D)
                                body += std::format(" else {{ laneActive=activeStack[{}]&&!laneActive; }}", depth - 1);
                            body += "\n";
                        }
                    } else {
                        // R700 POP never jumps; its address field is ignored.
                        // Retain strict PUSH handling until its reconvergence fields are modeled.
                        if (op == 0x0B && (w0 || count))
                            throw std::runtime_error(std::format("unsupported stack control fields: cf={} op={} count={} words={:08X},{:08X}", cf / 2,
                                                                 op, count, w0, w1));
                        if (op == 0x0B)
                            push();
                        else
                            pop(count);
                    }
                } else if (op == CF_LOOP_START_DX10) {
                    const auto start = unsigned(cf / 2);
                    if (!isSupportedLoopWord(w1, false) || w0 <= start + 1 || w0 > words.size() / 2 ||
                        isAluClause(words[std::size_t(w0) * 2 - 1]) || cfInst(words[std::size_t(w0) * 2 - 1]) != CF_LOOP_END ||
                        words[std::size_t(w0) * 2 - 2] != start + 1)
                        throw std::runtime_error(std::format("unsupported loop start: cf={} words={:08X},{:08X}", start, w0, w1));
                    // Lanes inactive on entry skip the loop; the rest iterate with the entry state.
                    maskedControl = true;
                    rootMaskChanged = true;
                    allActive = false;
                    maskUniform = false;
                    varyingControlSeen = true;
                    loops.push_back({start, w0 - 1, depth, unsigned(loopRanges.size())});
                    loopRanges.emplace_back(start, w0 - 1);
                    body += std::format("if(!laneActive) pc={}u;\n}}\n", w0);
                    body += std::format("if(pc<={}u) {{ for(uint loopIterations{}=0u;;) {{ pc={}u; laneActive=true;\n", w0 - 1, loops.back().index,
                                        start + 1);
                    continue;
                } else if (op == CF_LOOP_END || op == CF_LOOP_BREAK || op == CF_LOOP_CONTINUE) {
                    const bool end = op == CF_LOOP_END;
                    const auto count = w1 & 7u;
                    if (loops.empty() || !isSupportedLoopWord(w1, !end) ||
                        (end ? (cf / 2 != loops.back().end || w0 != loops.back().start + 1 || depth != loops.back().depth)
                             : (w0 != loops.back().end || count > depth - loops.back().depth)))
                        throw std::runtime_error(std::format("unsupported loop control: cf={} op={:#x} words={:08X},{:08X}", cf / 2, op, w0, w1));
                    if (end) {
                        body += std::format("if(!laneActive || ++loopIterations{}>={}u) break;\n}}\n}} laneActive=true; }}\n", loops.back().index,
                                            kLoopIterationLimit);
                        loops.pop_back();
                        continue;
                    }
                    if (op == CF_LOOP_BREAK)
                        body += "if(laneActive) break;\n";
                    else
                        body += std::format("if(laneActive) pc={}u; else {{\n", loops.back().end);
                    pop(count);
                    if (op == CF_LOOP_CONTINUE)
                        body += "}\n";
                } else {
                    constexpr auto controlMask = (1u << 21) | (127u << 23) | (1u << 31);
                    if ((op != CF_NOP && op != CF_RETURN && !(vertexStage && op == CF_CALL_FS)) || w0 || (w1 & ~controlMask))
                        throw std::runtime_error(std::format("unsupported control flow: cf={} op={:#x} words={:08X},{:08X}", cf / 2, op, w0, w1));
                }
                body += "}\n";
                if (cfEop(w1) || op == CF_RETURN) {
                    terminated = true;
                    break;
                }
            }
            noteIndexReads(clauseStart);
            if (!exported || !terminated)
                throw std::runtime_error("missing color/depth export or shader termination");
            if (streamStrides && (maskedControl || rootMaskChanged || !jumpTargets.empty() || !result.streamBufferMask || result.kills))
                throw std::runtime_error("masked stream output requires reference execution");
            if (streamStrides)
                result.streamStrides = *streamStrides;
            if (result.exportsColor && result.writesDepth && maskedControl)
                throw std::runtime_error("conditional mixed color/depth exports require per-output lane masks");
            // Emission uses explicit base LOD. With one source mip, identical
            // min/mag filters and no anisotropy, implicit sampling produces the
            // same texels without helper derivatives. Validate that per draw;
            // shader-wide rejection would also discard these safe resources.
            result.requiresDerivativeFreeSampling = !scalarReference && varyingWholeQuadUsed && implicitSamples;
            if (depth || !loops.empty())
                throw std::runtime_error("unbalanced control-flow stack");
            // A jump stays within its own loops: none enters a loop body or leaves one.
            for (const auto [from, target]: jumpEdges)
                for (const auto [start, end]: loopRanges)
                    if ((from > start && from <= end) != (target > start && target <= end))
                        throw std::runtime_error("jump crosses a loop boundary");
            for (const auto [target, expectedDepth]: jumpTargets)
                if (target >= entryDepth.size() || entryDepth[target] != expectedDepth)
                    throw std::runtime_error("jump target has incompatible control-flow stack");
            // All targets of a single burst share the same execution mask. A
            // lane missing that burst is discarded by the wroteOutput guard.
            const bool sharedMask = colorInstructions == 1 && result.exportsColor && !result.writesDepth;
            // PUSH/POP may alter intermediate values while all exports still
            // execute at the restored root mask. Jumps and root changes remain unsafe.
            if (ignoredColorExports && !sharedMask && (scopedColorExport || rootMaskChanged || !jumpTargets.empty()))
                throw std::runtime_error("inactive color export specialization requires unconditional exports");
            if (!colorSlots.empty() && writtenSlots != exportedSlots)
                throw std::runtime_error("missing color export");
            result.requiresOnlyColorZero = ignoredColorExports;
            result.alwaysWritesColor = !vertexStage && result.exportsColor && !result.writesDepth && !result.kills &&
                                       (terminalUnconditionalColor || (!maskedControl && jumpTargets.empty()));
            // Reserve the remaining existing UBO slots for dynamic buffer reads.
            // Replay proves each bound block fits before native dispatch; larger
            // blocks retain reference execution rather than truncating a palette.
            if (!uniformBuffers.empty()) {
                const auto defaultCapacity = bufferWindow ? bufferWindow : unsigned((512 - result.uniforms.size()) / uniformBuffers.size());
                for (const auto bank: uniformBuffers) {
                    const auto capacity = bank < bufferWindows.size() && bufferWindows[bank] ? bufferWindows[bank] : defaultCapacity;
                    if (!capacity || result.uniforms.size() + std::size_t(capacity) > kUniformVectors)
                        throw std::runtime_error("dynamic uniform buffer budget exceeded");
                    result.uniformBuffers.push_back({bank, unsigned(result.uniforms.size()), capacity});
                    for (unsigned index = 0; index < capacity; ++index)
                        result.uniforms.push_back({bank, index});
                }
            }
            result.source = "#version 450\n" + interfaceVariables("in", linearInputs) +
                            "layout(location=0) out vec4 color;\n"
                            "layout(set=0,binding=0,std140) uniform Constants { vec4 c[256]; vec4 borders[16]; vec4 sampling[16]; } u;\n"
                            "vec4 cubeReference(float x,float y,float z) { vec3 a=abs(vec3(x,y,z)); "
                            "if(a.z>=a.x && a.z>=a.y) return vec4(-y,z<0.0?-x:x,z*2.0,z<0.0?5.0:4.0); "
                            "if(a.y>=a.x) return vec4(y<0.0?-z:z,x,y*2.0,y<0.0?3.0:2.0); "
                            "return vec4(-y,x<0.0?z:-z,x*2.0,x<0.0?1.0:0.0); }\n"
                            "float arrayLayerReference(float x,int layers) { float v=clamp(x,0.0,float(layers-1)); "
                            "return floor(v)+step(0.5,fract(v)); }\n"
                            "int offsetLevelReference(float lod,int levels) { "
                            "return (floatBitsToUint(lod)&0x7f800000u)==0x7f800000u ? 0 : int(clamp(floor(lod+0.5),0.0,float(levels-1))); }\n"
                            "vec2 offsetTexelsReference(vec2 uv,vec2 offset,ivec2 size) { return uv+offset/vec2(size); }\n"
                            "float clampReference(float x) { return isnan(x) ? 0.0 : clamp(x,0.0,1.0); }\n"
                            "vec3 srgbToLinear(vec3 c) { return mix(c/12.92,pow((c+0.055)/1.055,vec3(2.4)),greaterThan(c,vec3(0.04045))); }\n"
                            "vec4 srgbToLinear4(vec4 c) { return mix(c/12.92,pow((c+0.055)/1.055,vec4(2.4)),greaterThan(c,vec4(0.04045))); }\n"
                            "float minReference(float a,float b) { return isnan(a) ? b : isnan(b) ? a : min(a,b); }\n"
                            "float maxReference(float a,float b) { return isnan(a) ? b : isnan(b) ? a : max(a,b); }\n"
                            // Selects, not early returns: every call is inlined, and drivers compile
                            // the branches of a long vertex program noticeably slower.
                            "float roundEvenReference(float x) { float v=roundEven(x); "
                            "return isnan(x)||isinf(x) ? x : v==0.0 ? uintBitsToFloat(floatBitsToUint(x)&2147483648u) : v; }\n"
                            "float truncReference(float x) { float v=trunc(x); "
                            "return isnan(x)||isinf(x) ? x : v==0.0 ? uintBitsToFloat(floatBitsToUint(x)&2147483648u) : v; }\n"
                            "float sqrtReference(float x) { if(isnan(x)) return x; if(x<0.0) return uintBitsToFloat(2143289344u); "
                            "if(x==0.0||isinf(x)) return x; return sqrt(x); }\n"
                            "float logReference(float x) { if(isnan(x)) return x; if(x==0.0) return uintBitsToFloat(4286578688u); "
                            "if(x<0.0) return uintBitsToFloat(2143289344u); if(isinf(x)) return x; return log2(x); }\n"
                            "float logClamped(float x) { float v=logReference(x); return isinf(v)&&v<0.0 ? -uintBitsToFloat(2139095039u) : v; }\n";
            if (streamStrides) {
                const auto end = result.source.find("float arrayLayerReference");
                result.source.replace(0, end,
                                      std::format("#version 450\nlayout(local_size_x=64) in;\n"
                                                  "layout(set=0,binding=0,std140) uniform Constants {{ vec4 c[256]; vec4 borders[16]; vec4 "
                                                  "sampling[16]; vec4 k[{}]; }} u;\n"
                                                  "layout(set=0,binding=1,std430) readonly buffer Attributes {{ vec4 values[]; }} attributes;\n"
                                                  "layout(set=0,binding=2,std430) buffer OutputData {{ uint values[]; }} outputData;\n"
                                                  "layout(push_constant) uniform Dispatch {{ uint count; uint first; uint inputs; uint span; uvec4 "
                                                  "offsets; }} dispatch;\n",
                                                  kUniformVectors));
            } else if (vertexStage) {
                const auto end = result.source.find("float arrayLayerReference");
                result.source.replace(
                        0, end,
                        std::format(
                                "#version 450\nlayout(location=1) in vec4 attributes[16];\n{}"
                                "layout(location=16) noperspective out float windowDepth;\n"
                                "invariant gl_Position; precise gl_Position; precise windowDepth;\n"
                                "layout(set=1,binding=17,std140) uniform Constants {{ vec4 c[256]; vec4 borders[16]; vec4 sampling[16]; "
                                "vec4 k[{}]; }} u;\n"
                                "layout(push_constant) uniform Viewport {{ vec2 scale; float depthEnabled; float unused; vec4 window; vec2 depth; "
                                "layout(offset=48) ivec4 inputParams[4]; }} viewport;\n",
                                interfaceVariables("out"), kUniformVectors));
            } else if (!result.uniforms.empty()) {
                const auto end = result.source.find(" } u;");
                result.source.insert(end, std::format(" vec4 k[{}];", kUniformVectors));
            }
            result.source += R"(
// R700 truncates finite values and retains the low integer bits. Decode the
// float explicitly so host casts and SPIR-V conversion overflow cannot disagree.
uint floatToIntBits(float value) {
    uint bits=floatBitsToUint(value), sign=bits>>31;
    int exponent=int((bits>>23)&255u)-127;
    uint fraction=bits&8388607u;
    if(exponent==128) return fraction!=0u ? 0u : sign!=0u ? 2147483648u : 2147483647u;
    if(exponent<0||exponent>=55) return 0u;
    uint magnitude=fraction|8388608u;
    if(exponent<23) magnitude>>=uint(23-exponent);
    else magnitude<<=uint(exponent-23);
    return sign!=0u ? 0u-magnitude : magnitude;
}
uint floatToUintBits(float value) {
    if(isnan(value)||value<=0.0) return 0u;
    if(value>=4294967296.0) return 4294967295u;
    return uint(value);
}
int addressReference(float value) {
    return isnan(value)||isinf(value)||value < -256.0||value > 255.0 ? -256 : int(value);
}
int addressIntReference(int value) {
    return value < -256||value > 255 ? -256 : value;
}
float relativeConstant(int index,int channel) {
    return index < 0||index >= 256 ? uintBitsToFloat(2147483647u) : u.c[index][channel];
}
)";
            // Keep unaffected shader sources byte-identical so this correction
            // does not invalidate their disk cache or add first-use compilation.
            if (std::ranges::any_of(result.textures, [](const auto &b) { return b.borderSample && !b.planarPath; }))
                result.source += R"(vec4 sampleBorderReference(sampler2D tex,vec2 uv,vec4 border,float filterMode) {
    if(any(equal(floatBitsToUint(uv)&uvec2(0x7f800000u),uvec2(0x7f800000u)))) return border;
    vec2 size=vec2(textureSize(tex,0));
    if((int(filterMode)&1)==0) {
        if(any(lessThan(uv,vec2(0)))||any(greaterThanEqual(uv,vec2(1)))) return border;
        return texelFetch(tex,ivec2(floor(uv*size)),0);
    }
    // A linear footprint overlaps the image by the product of its two
    // one-dimensional coverages. Sample the in-bounds portion at the edge.
    vec2 weight=clamp(min(uv,vec2(1)-uv)*size+vec2(0.5),vec2(0),vec2(1));
    vec2 edge=vec2(0.5)/size;
    return mix(border,textureLod(tex,clamp(uv,edge,vec2(1)-edge),0.0),weight.x*weight.y);
}
)";
            if (planarSamples) // the same, for the only layer of a planar surface
                result.source += R"(vec4 sampleBorderReference(sampler2DArray tex,vec2 uv,vec4 border,float filterMode) {
    if(any(equal(floatBitsToUint(uv)&uvec2(0x7f800000u),uvec2(0x7f800000u)))) return border;
    vec2 size=vec2(textureSize(tex,0).xy);
    if((int(filterMode)&1)==0) {
        if(any(lessThan(uv,vec2(0)))||any(greaterThanEqual(uv,vec2(1)))) return border;
        return texelFetch(tex,ivec3(floor(uv*size),0),0);
    }
    vec2 weight=clamp(min(uv,vec2(1)-uv)*size+vec2(0.5),vec2(0),vec2(1));
    vec2 edge=vec2(0.5)/size;
    return mix(border,textureLod(tex,vec3(clamp(uv,edge,vec2(1)-edge),0.0),0.0),weight.x*weight.y);
}
)";
            if (comparisonSamples)
                result.source += R"(vec4 compareDepthReference(vec4 texels,float reference,int function) {
    vec4 value=vec4(reference);
    if(function==1) return vec4(lessThan(value,texels));
    if(function==2) return vec4(equal(value,texels));
    if(function==3) return vec4(lessThanEqual(value,texels));
    if(function==4) return vec4(greaterThan(value,texels));
    if(function==5) return vec4(notEqual(value,texels));
    if(function==6) return vec4(greaterThanEqual(value,texels));
    return vec4(function==7 ? 1.0 : 0.0);
}
)";
            result.source += R"(float arrayCoordinate(float v,int mode) {
    if(mode==0) return fract(v);
    if(mode==1) { float t=mod(v,2.0); return t>1.0 ? 2.0-t : t; }
    return clamp(v,0.0,1.0);
}
int arrayIndex(int v,int size,int mode) {
    return mode==0 ? ((v%size)+size)%size : clamp(v,0,size-1);
}
vec4 arrayTexel(sampler2DArray tex,ivec2 p,int layer,ivec2 size,ivec2 modes) {
    return texelFetch(tex,ivec3(arrayIndex(p.x,size.x,modes.x),arrayIndex(p.y,size.y,modes.y),layer),0);
}
vec4 sampleArrayReference(sampler2DArray tex,vec3 p,vec4 state) {
    ivec2 size=textureSize(tex,0).xy;
    ivec2 modes=ivec2(state.xy);
    // Border modes need out-of-range taps. The hardware sampler handles
    // filtering and border color, including fractional edge coverage.
    if(any(greaterThanEqual(modes,ivec2(4)))) {
        if(modes.x==4) p.x=clamp(p.x,0.0,1.0);
        if(modes.y==4) p.y=clamp(p.y,0.0,1.0);
        return textureLod(tex,p,0.0);
    }
    vec2 xy=vec2(arrayCoordinate(p.x,modes.x),arrayCoordinate(p.y,modes.y))*vec2(size);
    int layer=int(p.z);
    if((int(state.z)&1)==0) return arrayTexel(tex,ivec2(floor(xy)),layer,size,modes);
    vec2 pos=xy-vec2(0.5);
    ivec2 base=ivec2(floor(pos));
    vec2 fraction=fract(pos);
    vec4 a=arrayTexel(tex,base,layer,size,modes);
    vec4 b=arrayTexel(tex,base+ivec2(1,0),layer,size,modes);
    vec4 c=arrayTexel(tex,base+ivec2(0,1),layer,size,modes);
    vec4 d=arrayTexel(tex,base+ivec2(1,1),layer,size,modes);
    return mix(mix(a,b,fraction.x),mix(c,d,fraction.x),fraction.y);
}
)";
            result.source += R"(
vec3 cubeDirectionReference(vec3 coord) {
    vec2 p=(coord.xy-vec2(1.5))*2.0;
    int face=int(coord.z);
    if(face==0) return vec3(1.0,-p.y,-p.x);
    if(face==1) return vec3(-1.0,-p.y,p.x);
    if(face==2) return vec3(p.x,1.0,p.y);
    if(face==3) return vec3(p.x,-1.0,-p.y);
    if(face==4) return vec3(p.x,-p.y,1.0);
    return vec3(-p.x,-p.y,-1.0);
}
)";
            for (const auto &buffer: result.uniformBuffers)
                result.source += std::format("vec4 fetchBuffer{}(uint index,uint offset) {{ "
                                             "return index<{}u && offset<{}u-index ? u.k[{}u+index+offset] : vec4(0.0); }}\n",
                                             buffer.bank, buffer.count, buffer.count, buffer.first);
            // Both use sampling.w.
            if (std::ranges::any_of(result.textures, [](const auto &b) { return b.sizeQuery && b.comparison; }))
                throw std::runtime_error("size query of a depth-compared texture");
            for (const auto &b: result.textures)
                result.source += std::format("layout(set=0,binding={}) uniform sampler{} tex{};\n", b.binding,
                                             b.planarPath || b.type == TextureType::TwoDArray ? "2DArray"
                                             : b.type == TextureType::ThreeD  ? "3D"
                                             : b.type == TextureType::Cube    ? "CubeArray"
                                                                              : "2D",
                                             b.binding);
            for (std::size_t location = 1; location < colorSlots.size(); ++location)
                result.source += std::format("layout(location={}) out vec4 color{};\n", location, location);
            for (const auto resource: cubeIndices)
                body.insert(body.find('\n') + 1, std::format("float cubeIndex{}=0.0;\n", resource));
            // Static shaders retain scalar registers. AR-relative GPR sources
            // need the complete register file, including zero-initialized gaps.
            if (result.readsVertexIndex)
                body.insert(body.find('\n') + 1, "r[0][0]=uintBitsToFloat(uint(gl_VertexIndex));\n");
            if (result.readsInstanceIndex)
                body.insert(body.find('\n') + 1, "r[0][3]=uintBitsToFloat(uint(gl_InstanceIndex));\n");
            bool dynamicGpr = false;
            for (const auto &[key, groups]: program.clauses)
                for (const auto &group: groups)
                    for (const auto &instruction: group)
                        for (unsigned operand = 0; operand < (instruction.op3 ? 3u : 2u); ++operand)
                            dynamicGpr |= instruction.src[operand].rel && instruction.src[operand].sel < 128;
            // One variable per exported parameter, not an array the interface copies index
            // dynamically: drivers keep such arrays in memory and compile them much slower.
            std::string parameterChoice;
            if (vertexStage) {
                std::string parameters;
                for (unsigned target = 0; target < 32; ++target)
                    if (result.parameterMask >> target & 1) {
                        parameters += std::format("vec4 param{}=vec4(0.0);\n", target);
                        parameterChoice += std::format("p=={} ? param{} : ", target, target);
                    }
                body.insert(body.find('\n') + 1, parameters);
            }
            parameterChoice += "vec4(0.0)";
            if (dynamicGpr)
                body.insert(body.find('\n') + 1, "vec4 r[128]; for(int i=0;i<128;++i) r[i]=vec4(0.0);\n");
            else
                body = scalarizeRegisters(std::move(body));
            if (result.writesDepth)
                body.insert(body.find('\n') + 1, "gl_FragDepth=gl_FragCoord.z;\n");
            result.source += body;
            if (streamStrides)
                result.source += "}\n";
            else if (vertexStage)
                result.source += R"(
    gl_PointSize=1.0;
    float divisor=abs(position.w)>1e-6 ? position.w : 1.0;
    vec2 ndc=position.xy/divisor;
    vec2 screen=viewport.window.xy+(ndc*vec2(1.0,-1.0)+vec2(1.0))*viewport.window.zw;
    windowDepth=(viewport.depth.x+viewport.depth.y)*0.5+(position.z/divisor)*(viewport.depth.y-viewport.depth.x)*0.5;
    gl_Position=wroteOutput ? vec4((screen*viewport.scale-vec2(1.0))*divisor,viewport.depthEnabled!=0.0 ? windowDepth*divisor : 0.0,divisor) : vec4(2.0,2.0,2.0,1.0);
    vec4 inputs[16]; for(int i=0;i<16;++i) { int p=viewport.inputParams[i/4][i%4]; inputs[i]=)" +
                                 parameterChoice + "; }\n" + interfaceCopies() + "}\n";
            else
                result.source += "if(!wroteOutput||killed) discard;\n}\n";
        } catch (const EscapedQuadWrite &error) {
            result = {};
            result.escapedQuadWrite = true;
            result.error = error.what();
        } catch (const std::runtime_error &error) {
            result = {};
            result.error = error.what();
        }
        if (result)
            result.sourceHash = std::hash<std::string_view>{}(result.source) | 1u;
        return result;
    }
    namespace {
        // Notes on a lowered shader what produced it.
        FragmentShader described(FragmentShader shader, LoweringRecipe recipe, const Program &program, std::span<const TextureType> resourceTypes)
        {
            if (shader) {
                recipe.words = program.words;
                if (recipe.kind == LoweringRecipe::Kind::Vertex || recipe.kind == LoweringRecipe::Kind::StreamOut)
                    recipe.resourceTypes.assign(resourceTypes.begin(), resourceTypes.end());
                else // only what the source depends on: equal shaders have equal recipes
                    for (const auto &texture: shader.textures) {
                        const auto type = texture.planarPath ? TextureType::TwoDArray : texture.type;
                        if (type == TextureType::TwoD)
                            continue;
                        if (recipe.resourceTypes.size() <= texture.resource)
                            recipe.resourceTypes.resize(texture.resource + 1);
                        recipe.resourceTypes[texture.resource] = type;
                    }
                shader.recipe = std::make_shared<const LoweringRecipe>(std::move(recipe));
            }
            return shader;
        }
    } // namespace
    FragmentShader lowerFragmentShader(const Program &program, std::span<const TextureType> resourceTypes, bool onlyColorZero, unsigned colorExport,
                                       unsigned positionRegister, unsigned frontFace, unsigned linearInputs)
    {
        LoweringRecipe recipe{.kind = LoweringRecipe::Kind::Fragment, .onlyColorZero = onlyColorZero};
        recipe.colorExport = colorExport;
        recipe.positionRegister = positionRegister;
        recipe.frontFace = frontFace;
        recipe.linearInputs = linearInputs;
        return described(lowerShader(program, resourceTypes, false, onlyColorZero, colorExport, 0, {}, nullptr, positionRegister, false, {},
                                     frontFace, linearInputs),
                         std::move(recipe), program, resourceTypes);
    }
    FragmentShader lowerReferenceColor(const Program &program, std::span<const TextureType> resourceTypes, unsigned colorExport,
                                       unsigned positionRegister, unsigned frontFace, unsigned linearInputs)
    {
        // The CPU interpreter executes ALU clauses on active lanes and samples
        // implicit textures at base LOD. Retain all other validation, including
        // the prohibition on whole-quad mask updates and divergent LOD queries.
        LoweringRecipe recipe{.kind = LoweringRecipe::Kind::ReferenceColor};
        recipe.colorExport = colorExport;
        recipe.positionRegister = positionRegister;
        recipe.frontFace = frontFace;
        recipe.linearInputs = linearInputs;
        return described(
                lowerShader(program, resourceTypes, false, true, colorExport, 0, {}, nullptr, positionRegister, true, {}, frontFace, linearInputs),
                std::move(recipe), program, resourceTypes);
    }
    FragmentShader lowerColorExports(const Program &program, std::span<const TextureType> resourceTypes, std::span<const unsigned> slots,
                                     unsigned positionRegister, bool scalarReference, unsigned frontFace, unsigned linearInputs)
    {
        LoweringRecipe recipe{.kind = LoweringRecipe::Kind::ColorExports, .scalarReference = scalarReference};
        recipe.positionRegister = positionRegister;
        recipe.frontFace = frontFace;
        recipe.linearInputs = linearInputs;
        recipe.slots.assign(slots.begin(), slots.end());
        return described(
                lowerShader(program, resourceTypes, false, true, 0, 0, {}, nullptr, positionRegister, scalarReference, slots, frontFace, linearInputs),
                std::move(recipe), program, resourceTypes);
    }
    VertexShader withVertexIndexAttribute(const VertexShader &shader, unsigned slot)
    {
        VertexShader result = shader;
        const auto replace = [&](const std::string &from, const std::string &to) {
            const auto at = result.source.find(from);
            if (at != std::string::npos)
                result.source.replace(at, from.size(), to);
            return at != std::string::npos;
        };
        if (!shader || slot >= 16 ||
            !replace(std::format("=attributes[{}];", slot), slot == 0  ? "=vec4(1.0);"
                                                            : slot < 4 ? "=vec4(0.0,0.0,0.0,1.0);"
                                                                       : "=vec4(0.0);") ||
            (shader.readsVertexIndex && !replace("uint(gl_VertexIndex)", std::format("uint(attributes[{}].x)", slot))) ||
            (shader.readsInstanceIndex && !replace("uint(gl_InstanceIndex)", std::format("uint(attributes[{}].y)", slot)))) {
            result = {};
            result.error = "vertex index attribute unavailable";
            return result;
        }
        result.sourceHash = std::hash<std::string_view>{}(result.source) | 1u;
        if (shader.recipe) {
            auto recipe = *shader.recipe;
            recipe.vertexIndexSlot = slot;
            result.recipe = std::make_shared<const LoweringRecipe>(std::move(recipe));
        }
        return result;
    }
    FragmentShader lowerStreamOutShader(const Program &program, const std::array<unsigned, 4> &strides, const UniformBufferWindows &bufferWindows)
    {
        return described(lowerShader(program, {}, true, false, 0, 0, bufferWindows, &strides),
                         {.kind = LoweringRecipe::Kind::StreamOut, .bufferWindows = bufferWindows, .strides = strides}, program, {});
    }
    FragmentShader lowerAgain(const LoweringRecipe &recipe)
    {
        const auto program = decodeProgram(recipe.words);
        switch (recipe.kind) {
            case LoweringRecipe::Kind::Fragment:
                return lowerFragmentShader(*program, recipe.resourceTypes, recipe.onlyColorZero, recipe.colorExport, recipe.positionRegister,
                                           recipe.frontFace, recipe.linearInputs);
            case LoweringRecipe::Kind::ReferenceColor:
                return lowerReferenceColor(*program, recipe.resourceTypes, recipe.colorExport, recipe.positionRegister, recipe.frontFace,
                                           recipe.linearInputs);
            case LoweringRecipe::Kind::ColorExports:
                return lowerColorExports(*program, recipe.resourceTypes, recipe.slots, recipe.positionRegister, recipe.scalarReference,
                                         recipe.frontFace, recipe.linearInputs);
            case LoweringRecipe::Kind::Vertex: {
                auto shader = lowerVertexShader(*program, recipe.resourceTypes, recipe.bufferWindow, recipe.bufferWindows);
                return shader && recipe.vertexIndexSlot ? withVertexIndexAttribute(shader, *recipe.vertexIndexSlot) : shader;
            }
            case LoweringRecipe::Kind::StreamOut:
                return lowerStreamOutShader(*program, recipe.strides, recipe.bufferWindows);
        }
        return {};
    }
    bool FragmentShaderCache::hasUnconditionalColorOnlyEffects(const std::vector<std::uint32_t> &words)
    {
        if (const auto found = m_colorOnlyEffects.find(words); found != m_colorOnlyEffects.end())
            return found->second;
        const bool safe = [&] {
            auto program = *decodeProgram(words);
            if (!program.valid)
                return false;
            // Texture results cannot matter to a proven unconditional color-only
            // export when every color output is disabled. Remove only known
            // read-only TEX clauses for effect analysis, never for execution.
            // The ordinary lowering still validates all ALU/control/export effects,
            // rejecting kills, memory operations, depth exports and masked coverage.
            for (std::size_t cf = 0; cf + 1 < words.size(); cf += 2) {
                const auto w0 = words[cf], w1 = words[cf + 1];
                if (isAluClause(w1))
                    continue;
                if (cfInst(w1) == CF_TEX) {
                    constexpr auto cfMask = (7u << 10) | (1u << 19) | (1u << 21) | (1u << 22) | (127u << 23) | (1u << 31);
                    if (w1 & ~cfMask)
                        return false;
                    const auto count = (((w1 >> 10) & 7) | ((w1 >> 16) & 8)) + 1;
                    for (unsigned i = 0; i < count; ++i) {
                        const auto offset = std::uint64_t(w0) * 2 + std::uint64_t(i) * 4;
                        if (offset + 3 >= words.size())
                            return false;
                        const auto op = words[offset] & 31;
                        if (op != 0x0E && op != 0x0F && op != 0x10 && op != 0x11 && op != 0x13 && op != 0x18 && op != 0x1B)
                            return false;
                        if ((words[offset] & ~(31u | (255u << 8) | (127u << 16))) || (words[offset + 1] & ~(127u | (0xFFFu << 9) | (15u << 28))) ||
                            ((words[offset + 2] & 0x7FFF) && op != 0x11 && op != 0x13))
                            return false;
                    }
                    program.words[cf] = 0;
                    program.words[cf + 1] = w1 & ((1u << 21) | (1u << 31)); // NOP with the original termination/barrier.
                }
                if (cfEop(w1) || cfInst(w1) == CF_RETURN)
                    break;
            }
            const auto effects = lowerFragmentShader(program, {}, true);
            return effects && effects.alwaysWritesColor;
        }();
        if (m_colorOnlyEffects.size() >= maxEntries)
            m_colorOnlyEffects.clear();
        if (words.size() <= 16384)
            m_colorOnlyEffects.emplace(words, safe);
        return safe;
    }
    VertexShader lowerVertexShader(const Program &program, std::span<const TextureType> resourceTypes, unsigned bufferWindow,
                                   const UniformBufferWindows &bufferWindows)
    {
        VertexShader shader;
        static_cast<FragmentShader &>(shader) =
                described(lowerShader(program, resourceTypes, true, false, 0, bufferWindow, bufferWindows),
                          {.kind = LoweringRecipe::Kind::Vertex, .bufferWindow = bufferWindow, .bufferWindows = bufferWindows}, program,
                          resourceTypes);
        return shader;
    }
    std::shared_ptr<const VertexShader> VertexShaderCache::get(const std::vector<std::uint32_t> &words, unsigned bufferWindow,
                                                               const UniformBufferWindows &bufferWindows)
    {
        if (bufferWindow || std::ranges::any_of(bufferWindows, [](unsigned size) { return size != 0; })) {
            // Rare: only programs whose blocks outgrow the default budget, a few window sizes each.
            auto &shader = m_windowed[{bufferWindow, bufferWindows, words}];
            if (!shader)
                shader = std::make_shared<const VertexShader>(lowerVertexShader(*decodeProgram(words), {}, bufferWindow, bufferWindows));
            return shader;
        }
        if (const auto it = m_entries.find(words); it != m_entries.end())
            return it->second;
        auto shader = std::make_shared<const VertexShader>(lowerVertexShader(*decodeProgram(words)));
        if (m_entries.size() >= 4096)
            m_entries.clear();
        if (words.size() <= 16384 && shader->source.size() <= std::size_t{256} * 1024)
            m_entries.emplace(words, shader);
        return shader;
    }
} // namespace Core::Gfx::Latte
