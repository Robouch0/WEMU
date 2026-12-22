#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace Core::Gfx {
    enum class ColorFormat {
        RGBA8,
        RGBA32Float,
        R11G11B10Float,
        RG32Float,
        R32Float,
        R16Float,
        RG16Float,
        RGBA16Float,
        R16Unorm,
        RG16Unorm,
        RGBA16Unorm
    };
    constexpr unsigned colorElementBytes(ColorFormat format)
    {
        switch (format) {
            case ColorFormat::RGBA32Float:
                return 16;
            case ColorFormat::RG32Float:
            case ColorFormat::RGBA16Float:
            case ColorFormat::RGBA16Unorm:
                return 8;
            case ColorFormat::R16Float:
            case ColorFormat::R16Unorm:
                return 2;
            default:
                return 4;
        }
    }
    // Float formats keep their own range and precision. Eight bits per channel clamped HDR values
    // and quantized depths: MK8's shadow maps (0x81E, 0x80E) turned into bands and saw teeth, and
    // its half-float lighting and tone data (0x806, 0x810, 0x820) burnt highlights yellow.
    // 16-bit UNORM (5, 0xF, 0x1F) holds what eight bits cannot: BotW renders terrain heights to it.
    constexpr ColorFormat colorFormat(unsigned gx2Format)
    {
        switch (gx2Format) {
            case 5:
                return ColorFormat::R16Unorm;
            case 0xF:
                return ColorFormat::RG16Unorm;
            case 0x1F:
                return ColorFormat::RGBA16Unorm;
            case 0x823:
                return ColorFormat::RGBA32Float;
            case 0x816:
                return ColorFormat::R11G11B10Float;
            case 0x81E:
                return ColorFormat::RG32Float;
            case 0x80E:
                return ColorFormat::R32Float;
            case 0x806:
                return ColorFormat::R16Float;
            case 0x810:
                return ColorFormat::RG16Float;
            case 0x820:
                return ColorFormat::RGBA16Float;
            default:
                return ColorFormat::RGBA8;
        }
    }
    // Stored channels; missing ones read as 0 (and alpha as 1).
    constexpr unsigned colorChannels(ColorFormat format)
    {
        switch (format) {
            case ColorFormat::R32Float:
            case ColorFormat::R16Float:
            case ColorFormat::R16Unorm:
                return 1;
            case ColorFormat::RG32Float:
            case ColorFormat::RG16Float:
            case ColorFormat::RG16Unorm:
                return 2;
            case ColorFormat::R11G11B10Float:
                return 3;
            default:
                return 4;
        }
    }
    constexpr bool halfFloatFormat(ColorFormat format)
    {
        return format == ColorFormat::R16Float || format == ColorFormat::RG16Float || format == ColorFormat::RGBA16Float;
    }
    constexpr bool unorm16Format(ColorFormat format)
    {
        return format == ColorFormat::R16Unorm || format == ColorFormat::RG16Unorm || format == ColorFormat::RGBA16Unorm;
    }
    // Stored as one little-endian 16-bit word per channel.
    constexpr bool wordChannelFormat(ColorFormat format) { return halfFloatFormat(format) || unorm16Format(format); }
    inline float decodeHalf(std::uint16_t bits)
    {
        const std::uint32_t sign = std::uint32_t(bits & 0x8000u) << 16, exponent = (bits >> 10) & 0x1F, mantissa = bits & 0x3FF;
        if (!exponent) {
            const float value = std::ldexp(float(mantissa), -24);
            return sign ? -value : value;
        }
        if (exponent == 31)
            return std::bit_cast<float>(sign | 0x7F800000u | (mantissa << 13));
        return std::bit_cast<float>(sign | ((exponent + 112) << 23) | (mantissa << 13));
    }
    // Round to nearest even; overflow becomes infinity, NaN stays NaN.
    inline std::uint16_t encodeHalf(float value)
    {
        const auto bits = std::bit_cast<std::uint32_t>(value);
        const std::uint16_t sign = std::uint16_t((bits >> 16) & 0x8000u);
        const std::uint32_t exponent = (bits >> 23) & 0xFF, mantissa = bits & 0x7FFFFF;
        if (exponent == 0xFF)
            return std::uint16_t(sign | 0x7C00u | (mantissa ? 0x200u | (mantissa >> 13) : 0u));
        const int unbiased = int(exponent) - 127;
        if (unbiased > 15)
            return std::uint16_t(sign | 0x7C00u);
        if (unbiased >= -14) {
            std::uint32_t half = (std::uint32_t(unbiased + 15) << 10) | (mantissa >> 13);
            const std::uint32_t rest = mantissa & 0x1FFF;
            half += rest > 0x1000 || (rest == 0x1000 && (half & 1)); // a carry correctly reaches the exponent
            return std::uint16_t(sign | half);
        }
        if (unbiased < -25)
            return sign;
        // Subnormal: the implicit one joins the mantissa before rounding.
        const std::uint32_t full = mantissa | 0x800000u;
        const unsigned shift = unsigned(-unbiased - 14 + 13);
        std::uint32_t half = full >> shift;
        const std::uint32_t rest = full & ((1u << shift) - 1), halfway = 1u << (shift - 1);
        half += rest > halfway || (rest == halfway && (half & 1));
        return std::uint16_t(sign | half);
    }
    // Unsigned five-bit exponent, bias 15; R/G have six fraction bits, B has five.
    inline float decodeUnsignedFloat(unsigned bits, unsigned fractionBits)
    {
        const auto exponent = bits >> fractionBits;
        const auto fraction = bits & ((1u << fractionBits) - 1);
        if (exponent == 31)
            return std::bit_cast<float>(0x7F800000u | (fraction << (23 - fractionBits)));
        if (!exponent)
            return std::ldexp(float(fraction), -14 - int(fractionBits));
        return std::ldexp(1.f + float(fraction) / float(1u << fractionBits), int(exponent) - 15);
    }
    inline unsigned encodeUnsignedFloat(float value, unsigned fractionBits)
    {
        const auto bits = std::bit_cast<std::uint32_t>(value);
        if (std::isnan(value))
            return (31u << fractionBits) | (1u << (fractionBits - 1));
        if (value <= 0.f)
            return 0;
        const int exponent = int((bits >> 23) & 255) - 127 + 15;
        if (exponent >= 31)
            return 31u << fractionBits;
        if (exponent <= 0) {
            const double scaled = std::ldexp(double(value), 14 + int(fractionBits));
            const auto floor = unsigned(scaled);
            const auto remainder = scaled - floor;
            return floor + unsigned(remainder > .5 || (remainder == .5 && (floor & 1)));
        }
        const unsigned shift = 23 - fractionBits;
        const auto fraction = bits & 0x7FFFFFu;
        const auto rounded = (fraction + (1u << (shift - 1)) - 1 + ((fraction >> shift) & 1)) >> shift;
        // A fraction carry also carries into the exponent (including infinity).
        return (unsigned(exponent) << fractionBits) + rounded;
    }
    // Display bytes of packed R11G11B10 elements (the clamped value rounded half away from zero, as
    // every scan-out copy rounds). Each channel depends only on its own bits, so the float decode
    // and rounding of a full-screen copy become two small tables built once.
    struct PackedFloatUnitBytes {
            std::array<std::uint8_t, 2048> eleven; // R and G: six fraction bits
            std::array<std::uint8_t, 1024> ten; // B: five fraction bits
            std::array<std::uint8_t, 3> operator()(const std::uint8_t *bytes) const
            {
                const auto bits =
                        std::uint32_t(bytes[0]) | (std::uint32_t(bytes[1]) << 8) | (std::uint32_t(bytes[2]) << 16) | (std::uint32_t(bytes[3]) << 24);
                return {eleven[bits & 0x7FF], eleven[(bits >> 11) & 0x7FF], ten[bits >> 22]};
            }
    };
    inline std::uint8_t unitByte(double value) { return static_cast<std::uint8_t>(std::lround(std::clamp(value, 0.0, 1.0) * 255.0)); }
    inline const PackedFloatUnitBytes &packedFloatUnitBytes()
    {
        static const PackedFloatUnitBytes tables = [] {
            PackedFloatUnitBytes result;
            for (unsigned bits = 0; bits < result.eleven.size(); ++bits)
                result.eleven[bits] = unitByte(decodeUnsignedFloat(bits, 6));
            for (unsigned bits = 0; bits < result.ten.size(); ++bits)
                result.ten[bits] = unitByte(decodeUnsignedFloat(bits, 5));
            return result;
        }();
        return tables;
    }
    inline std::array<float, 4> readFloatColor(const std::uint8_t *bytes, ColorFormat format = ColorFormat::RGBA32Float)
    {
        if (format == ColorFormat::R11G11B10Float) {
            const auto bits =
                    std::uint32_t(bytes[0]) | (std::uint32_t(bytes[1]) << 8) | (std::uint32_t(bytes[2]) << 16) | (std::uint32_t(bytes[3]) << 24);
            return {decodeUnsignedFloat(bits & 0x7FF, 6), decodeUnsignedFloat((bits >> 11) & 0x7FF, 6), decodeUnsignedFloat(bits >> 22, 5), 1.f};
        }
        std::array<float, 4> value{0, 0, 0, 1};
        if (unorm16Format(format)) {
            for (unsigned c = 0; c < colorChannels(format); ++c)
                value[c] = float(bytes[c * 2] | (bytes[c * 2 + 1] << 8)) / 65535.f;
            return value;
        }
        if (halfFloatFormat(format)) {
            for (unsigned c = 0; c < colorChannels(format); ++c)
                value[c] = decodeHalf(std::uint16_t(bytes[c * 2] | (bytes[c * 2 + 1] << 8)));
            return value;
        }
        std::memcpy(value.data(), bytes, colorChannels(format) * sizeof(float));
        return value;
    }
    inline void writeFloatColor(std::uint8_t *bytes, const std::array<float, 4> &value, unsigned mask, ColorFormat format = ColorFormat::RGBA32Float)
    {
        if (format == ColorFormat::R11G11B10Float) {
            auto bits = std::uint32_t(bytes[0]) | (std::uint32_t(bytes[1]) << 8) | (std::uint32_t(bytes[2]) << 16) | (std::uint32_t(bytes[3]) << 24);
            constexpr unsigned shifts[]{0, 11, 22}, masks[]{0x7FF, 0x7FF, 0x3FF};
            for (unsigned c = 0; c < 3; ++c)
                if (mask & (1u << c))
                    bits = (bits & ~(masks[c] << shifts[c])) | (encodeUnsignedFloat(value[c], c == 2 ? 5 : 6) << shifts[c]);
            for (unsigned b = 0; b < 4; ++b)
                bytes[b] = bits >> (b * 8);
            return;
        }
        if (unorm16Format(format)) {
            for (unsigned c = 0; c < colorChannels(format); ++c)
                if (mask & (1u << c)) {
                    // NaN converts to 0, like every UNORM export.
                    const auto word = std::uint16_t(value[c] > 0.f ? std::lround(double(std::min(value[c], 1.f)) * 65535.0) : 0);
                    bytes[c * 2] = std::uint8_t(word);
                    bytes[c * 2 + 1] = std::uint8_t(word >> 8);
                }
            return;
        }
        if (halfFloatFormat(format)) {
            for (unsigned c = 0; c < colorChannels(format); ++c)
                if (mask & (1u << c)) {
                    const auto half = encodeHalf(value[c]);
                    bytes[c * 2] = std::uint8_t(half);
                    bytes[c * 2 + 1] = std::uint8_t(half >> 8);
                }
            return;
        }
        for (unsigned c = 0; c < colorChannels(format); ++c)
            if (mask & (1u << c))
                std::memcpy(bytes + c * sizeof(float), &value[c], sizeof(float));
    }
    inline std::array<float, 4> blendFloatColor(const std::array<float, 4> &src, const std::array<float, 4> &dst, unsigned colorSource,
                                                unsigned colorDestination, unsigned colorOperation, unsigned alphaSource, unsigned alphaDestination,
                                                unsigned alphaOperation, const std::array<std::uint8_t, 4> &constant)
    {
        const auto factor = [&](unsigned mode, unsigned c) {
            switch (mode) {
                case 0:
                    return 0.f;
                case 1:
                    return 1.f;
                case 2:
                    return src[c];
                case 3:
                    return 1.f - src[c];
                case 4:
                case 11:
                    return src[3];
                case 5:
                case 12:
                    return 1.f - src[3];
                case 6:
                    return dst[3];
                case 7:
                    return 1.f - dst[3];
                case 8:
                    return dst[c];
                case 9:
                    return 1.f - dst[c];
                case 10:
                    return c == 3 ? 1.f : std::min(src[3], 1.f - dst[3]);
                case 13:
                    return float(constant[c]) / 255.f;
                case 14:
                    return 1.f - float(constant[c]) / 255.f;
                case 19:
                    return float(constant[3]) / 255.f;
                case 20:
                    return 1.f - float(constant[3]) / 255.f;
                default:
                    return 1.f;
            }
        };
        std::array<float, 4> out;
        for (unsigned c = 0; c < 4; ++c) {
            const auto op = c == 3 ? alphaOperation : colorOperation;
            const auto s = src[c] * factor(c == 3 ? alphaSource : colorSource, c);
            const auto d = dst[c] * factor(c == 3 ? alphaDestination : colorDestination, c);
            out[c] = op == 1 ? s - d : op == 2 ? std::min(src[c], dst[c]) : op == 3 ? std::max(src[c], dst[c]) : op == 4 ? d - s : s + d;
        }
        return out;
    }
} // namespace Core::Gfx
