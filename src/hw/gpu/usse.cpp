#include "hw/gpu/usse.h"

#include "hw/gpu/chip_floats.h"
#include "hw/gpu/lanes.h"
#include "hw/gpu/usse_translator.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <utility>

#include "common/simd.h"

#define VITAEMU_F16C VITAEMU_SIMD

namespace vitaemu {

namespace {
constexpr unsigned at_once(unsigned lanes) { return (lanes + kLanesAtOnce - 1) / kLanesAtOnce * kLanesAtOnce; }
using Operation = UsseInstruction::Operation;
using Bank = UsseOperand::Bank;

// What the numbers of the constants stand for: a 32-bit float takes its first part from the
// first word and its second part from the second; four 16-bit floats are both words.
constexpr std::uint32_t kConstants[64][2] = {
    {0x00000000, 0x00000000}, {0x00000000, 0x3f800000}, {0x3f800000, 0x00000000}, {0x3f800000, 0x3f800000},
    {0x40000000, 0x40800000}, {0x41000000, 0x41800000}, {0x42000000, 0x42800000}, {0x43000000, 0x43800000},
    {0x44000000, 0x44800000}, {0x45000000, 0x45800000}, {0x46000000, 0x46800000}, {0x47000000, 0x47800000},
    {0x3f000000, 0x3e800000}, {0x3e000000, 0x3d800000}, {0x3d000000, 0x3c800000}, {0x3c000000, 0x3b800000},
    {0x3b000000, 0x3a800000}, {0x3a000000, 0x39800000}, {0x39000000, 0x38800000}, {0x38000000, 0x37800000},
    {0x402df854, 0x3ebc5ab2}, {0x3fb504f3, 0x3f3504f3}, {0x40490fdb, 0x3fc90fdb}, {0x3f490fdb, 0x3ec90fdb},
    {0x40c90fdb, 0x41490fdb}, {0x41c90fdb, 0x00000000}, {0x37800000, 0x38000000}, {0x37800080, 0x38000100},
    {0x35d00d01, 0x37b60b61}, {0x39888889, 0x3b2aaaab}, {0x3caaaaab, 0x3e000000}, {0x3f000000, 0x3f800000},
    {0x00000000, 0x3c000000}, {0x00000000, 0x00000000}, {0x3c003c00, 0x3c003c00}, {0x44004000, 0x4c004800},
    {0x54005000, 0x5c005800}, {0x64006000, 0x6c006800}, {0x74007000, 0x00007800}, {0x34003800, 0x2c003000},
    {0x24002800, 0x1c002000}, {0x14001800, 0x0c001000}, {0x04000800, 0x00000000}, {0x35e2416f, 0x00000000},
    {0x39a83da8, 0x00000000}, {0x3e484248, 0x36483a48}, {0x4a484648, 0x00004e48}, {0x00000000, 0x00000000},
    {0x00000000, 0x19550c44}, {0x30002555, 0x3c003800}, {0x00000000, 0x00000000}, {0x00000000, 0x00000000},
    {0x00000000, 0x00000000}, {0x00000000, 0x00000000}, {0x00000000, 0x00000000}, {0x00000000, 0x00000000},
    {0xffffffff, 0x00000000}, {0xffffffff, 0x00000000}, {0xffffffff, 0x00000000}, {0xffffffff, 0x00000000},
    {0x7fff7fff, 0x00000000}, {0x7fff7fff, 0x00000000}, {0x7fff7fff, 0x00000000}, {0x7fff7fff, 0x00000000}};

// What a format's whole numbers go up to.
float largest(UsseFormat format) {
    switch (format) {
    case UsseFormat::U8: return 255.0f;
    case UsseFormat::S8: return 127.0f;
    case UsseFormat::U16: return 65535.0f;
    case UsseFormat::S16: return 32767.0f;
    case UsseFormat::C10:  // what 1.0 is
        return 255.0f;
    default: return 1.0f;
    }
}
bool whole(UsseFormat format) { return !is_float(format); }
// Where a channel of a narrow format is: in which register, from which bit. Not of 10-bit fixed
// point, whose fourth is in two registers: the four lie one behind the other in 40 bits.
struct Place {
    unsigned word, shift;
};
Place place_of(UsseFormat format, unsigned channel) {
    const unsigned width = width_of(format);
    const unsigned each = 32 / width;
    return {channel / each, channel % each * width};
}
}  // namespace

float from_half(std::uint32_t half) {
    const std::uint32_t sign = (half & 0x8000) << 16;
    const std::uint32_t exponent = half >> 10 & 31;
    const std::uint32_t fraction = half & 1023;
    if (exponent == 31)
        return std::bit_cast<float>(sign | 0x7F80'0000 | fraction << 13 | (fraction ? 0x0040'0000 : 0));
    if (exponent == 0) {
        const float small = static_cast<float>(fraction) * (1.0f / 16777216.0f);
        return sign ? -small : small;
    }
    return std::bit_cast<float>(sign | (exponent + 112) << 23 | fraction << 13);
}

std::uint32_t to_half(float value) {  // to the nearest, and to the even one of two
    const auto bits = std::bit_cast<std::uint32_t>(value);
    const std::uint32_t sign = bits >> 16 & 0x8000;
    const std::uint32_t rest = bits & 0x7FFF'FFFF;
    if (rest > 0x7F80'0000)
        return sign | 0x7E00 | (rest >> 13 & 0x1FF);
    if (rest >= 0x477F'F000)
        return sign | 0x7C00;
    const auto round = [](std::uint32_t v, unsigned shift) {
        const std::uint32_t half = 1u << (shift - 1);
        const std::uint32_t kept = v >> shift;
        const std::uint32_t lost = v & ((1u << shift) - 1);
        return kept + (lost > half || (lost == half && (kept & 1)));
    };
    if (rest >= 0x3880'0000)
        return sign | round(rest - 0x3800'0000, 13);
    const std::uint32_t exponent = rest >> 23;
    if (exponent < 102)
        return sign;
    return sign | round((rest & 0x7F'FFFF) | 0x80'0000, 126 - exponent);
}

std::uint32_t to_shader_half(float value) {
    const std::uint32_t half = to_half(value);
    const std::uint32_t sign = half & 0x8000;
    const bool beyond = (half & 0x7FFF) == 0x7C00 && std::isfinite(value) && std::abs(value) >= 65536.0f;
    if (value != value)
        return sign | 0x7FFF;
    return beyond ? sign | 0x7BFF : half;
}

#if VITAEMU_F16C
namespace {
// Eight at a time, as far as that goes; how many were done.
VITAEMU_AVX2 unsigned from_halves_eights(const std::uint32_t* words, unsigned half, float* out, unsigned count) {
    unsigned n = 0;
    const __m128i shift = _mm_cvtsi32_si128(half ? 16 : 0);
    const __m128i low = _mm_set1_epi32(0xFFFF);
    for (; n + 8 <= count; n += 8) {
        const __m128i a =
            _mm_and_si128(_mm_srl_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i*>(words + n)), shift), low);
        const __m128i b =
            _mm_and_si128(_mm_srl_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i*>(words + n + 4)), shift), low);
        _mm256_storeu_ps(out + n, _mm256_cvtph_ps(_mm_packus_epi32(a, b)));
    }
    _mm256_zeroupper();
    return n;
}

VITAEMU_AVX2 unsigned to_halves_eights(const float* values, std::uint32_t* out, unsigned count) {
    unsigned n = 0;
    for (; n + 8 <= count; n += 8) {
        const __m128i halves = _mm256_cvtps_ph(_mm256_loadu_ps(values + n), 0);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + n), _mm_unpacklo_epi16(halves, _mm_setzero_si128()));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + n + 4), _mm_unpackhi_epi16(halves, _mm_setzero_si128()));
    }
    _mm256_zeroupper();
    return n;
}
}  // namespace
#endif

void from_halves(const std::uint32_t* words, unsigned half, float* out, unsigned count) {
    unsigned n = 0;
#if VITAEMU_F16C
    if (eights())
        n = from_halves_eights(words, half, out, count);
#endif
    for (; n < count; n++)
        out[n] = from_half(words[n] >> (half ? 16 : 0) & 0xFFFF);
}

void to_halves(const float* values, std::uint32_t* out, unsigned count) {
    unsigned n = 0;
#if VITAEMU_F16C
    if (eights())
        n = to_halves_eights(values, out, count);
#endif
    for (; n < count; n++)
        out[n] = to_half(values[n]);
}

void to_shader_halves(const float* values, std::uint32_t* out, unsigned count) {
    to_halves(values, out, count);
    for (unsigned n = 0; n < count; n++) {
        if ((out[n] & 0x7C00) == 0x7C00)
            out[n] = to_shader_half(values[n]);
    }
}

namespace {
std::int32_t ten_of(std::uint32_t low, std::uint32_t high, unsigned channel) {
    const std::uint32_t v = channel == 3 ? low >> 30 | high << 2 : low >> (10 * channel);
    return std::clamp(static_cast<std::int32_t>(v << 22) >> 22, -kMostOfTen, kMostOfTen);
}
// The nearest whole number, the even one of two.
float nearest(float v) { return std::nearbyint(v); }
// Every bit is gone after as many steps as there are; what is signed leaves its sign.
std::uint32_t shifted(Operation operation, std::uint32_t v, std::uint32_t by) {
    switch (operation) {
    case Operation::ShiftLeft: return by > 31 ? 0 : v << by;
    case Operation::RotateLeft: return std::rotl(v, static_cast<int>(by & 31));
    case Operation::ShiftRight: return by > 31 ? 0 : v >> by;
    default: return static_cast<std::uint32_t>(static_cast<std::int32_t>(v) >> std::min(by, 31u));
    }
}
// The same of 16 bits.
std::uint32_t shifted_short(Operation operation, std::uint32_t v, std::uint32_t by) {
    switch (operation) {
    case Operation::RotateLeft: return std::rotl(static_cast<std::uint16_t>(v), static_cast<int>(by & 15));
    case Operation::ShiftRightSigned:
        return shifted(operation, static_cast<std::uint32_t>(static_cast<std::int16_t>(v)), by) & 0xFFFF;
    default: return shifted(operation, v, by) & 0xFFFF;
    }
}
}  // namespace

std::uint32_t UsseMachine::same_word(const UsseOperand& o, unsigned offset) {
    return o.bank == Bank::Constant ? kConstants[o.reg & 63][offset & 1] : o.value;
}

const std::uint32_t* UsseMachine::words(const UsseOperand& o, unsigned offset, Register& scratch) const {
    const unsigned reg = o.reg + offset;
    switch (o.bank) {
    case Bank::Temporary: return temporary[reg].data();
    case Bank::Primary: return primary[reg].data();
    case Bank::Output: return output[reg].data();
    case Bank::Internal:
        for (unsigned n = 0; n < lanes_; n++)
            scratch[n] = std::bit_cast<std::uint32_t>(internal_[o.reg][offset & 3][n]);
        return scratch.data();
    default: break;
    }
    std::fill_n(scratch.data(), lanes_, o.bank == Bank::Secondary ? (*secondary_)[reg] : same_word(o, offset));
    return scratch.data();
}

std::uint32_t* UsseMachine::target(const UsseOperand& o, unsigned offset) {
    const unsigned reg = o.reg + offset;
    switch (o.bank) {
    case Bank::Primary: return primary[reg].data();
    case Bank::Output: return output[reg].data();
    case Bank::Secondary: return &(*secondary_)[reg];  // only a program that runs once writes there
    case Bank::Internal:                               // whole numbers lie there as in any registers
        return reinterpret_cast<std::uint32_t*>(internal_[o.reg][offset & 3].data());
    default: return temporary[reg].data();
    }
}

unsigned UsseMachine::chosen(const UsseOperand& o, unsigned lane) const {
    // Of an index register the lower half counts
    const std::uint32_t from = temporary[kUsseIndexes + o.index - 1u][lane] & 0xFFFF;
    const unsigned reg = (o.reg + from * (o.twos ? 2 : 1)) & 0xFFFF;
    if (reg >= 128 && (!counts_ || (*counts_)[lane])) {
        throw GpuUnknown("a shader that reaches for register " + std::to_string(reg) + ", from number " +
                         std::to_string(o.reg) + " on");
    }
    return std::min(reg, 128u);
}

void UsseMachine::gather(const UsseInstruction& op) {
    const UsseOperand& o = op.source[0];
    const auto& bank = o.bank == Bank::Primary ? primary : output;
    for (unsigned n = 0; n < lanes_; n++) {
        if (!all_ && !active_[n])
            continue;
        const unsigned reg = chosen(o, n);
        for (unsigned k = 0; k < op.channels; k++) {
            std::uint32_t& to = temporary[op.target.reg + k][n];
            if (reg >= 128) {
                to = 0;
            } else if (o.bank == Bank::Secondary) {
                to = (*secondary_)[reg + k];
            } else if (o.bank == Bank::Temporary) {
                to = temporary[reg + k][n];
            } else {
                to = bank[reg + k][n];
            }
        }
    }
}

void UsseMachine::scatter(const UsseInstruction& op) {
    const UsseOperand& o = op.target;
    for (unsigned n = 0; n < lanes_; n++) {
        const unsigned reg = all_ || active_[n] ? chosen(o, n) : 128;
        for (unsigned k = 0; k < op.channels && reg < 128; k++) {
            const std::uint32_t v = temporary[op.source[0].reg + k][n];
            if (o.bank == Bank::Secondary) {
                (*secondary_)[reg + k] = v;  // only a program that runs once writes there
            } else if (o.bank == Bank::Primary) {
                primary[reg + k][n] = v;
            } else if (o.bank == Bank::Output) {
                output[reg + k][n] = v;
            } else {
                temporary[reg + k][n] = v;
            }
        }
    }
}

void UsseMachine::load(const UsseOperand& o, UsseFormat format, unsigned channel, float* out) const {
    const unsigned from = o.swizzle[channel];
    if (from >= 4) {
        static constexpr float kFixed[4] = {0.0f, 1.0f, 2.0f, 0.5f};
        std::fill_n(out, lanes_, kFixed[from - 4]);
    } else if (o.bank == Bank::Internal && !whole(format)) {
        std::copy_n(internal_[o.reg][from].data(), lanes_, out);
    } else if (format == UsseFormat::C10) {
        alignas(32) Register scratch[2];
        const std::uint32_t* const low = words(o, 0, scratch[0]);
        const std::uint32_t* const high = words(o, 1, scratch[1]);
        for (unsigned n = 0; n < lanes_; n++)
            out[n] = static_cast<float>(ten_of(low[n], high[n], from));
    } else {
        alignas(32) Register scratch;
        const unsigned width = width_of(format);
        const auto [word, shift] = place_of(format, from);
        const std::uint32_t* const in = words(o, word, scratch);
        if (format == UsseFormat::F32) {
            std::memcpy(out, in, lanes_ * sizeof(float));
        } else if (format == UsseFormat::F16) {
            from_halves(in, from & 1, out, lanes_);
        } else if (is_signed(format)) {
            for (unsigned n = 0; n < lanes_; n++)
                out[n] = static_cast<float>(static_cast<std::int32_t>(in[n] << (32 - width - shift)) >> (32 - width));
        } else {
            for (unsigned n = 0; n < lanes_; n++)
                out[n] = static_cast<float>(static_cast<std::int32_t>(in[n] >> shift & ((1u << width) - 1)));
        }
    }
    // The sign's bit alone: std::fabs of a Debug build changes what is not a number.
    if (o.absolute) {
        for (unsigned n = 0; n < lanes_; n++)
            out[n] = std::bit_cast<float>(std::bit_cast<std::uint32_t>(out[n]) & 0x7FFF'FFFF);
    }
    if (o.negate) {
        for (unsigned n = 0; n < lanes_; n++)
            out[n] = std::bit_cast<float>(std::bit_cast<std::uint32_t>(out[n]) ^ 0x8000'0000);
    }
}

// Every write of a register comes here: only the lanes that take part change, and only these bits.
void UsseMachine::put(std::uint32_t* to, const std::uint32_t* from, std::uint32_t bits) const {
    if (all_ && bits == ~0u) {
        std::memcpy(to, from, lanes_ * sizeof *to);
    } else if (all_) {
        for (unsigned n = 0; n < lanes_; n++)
            to[n] = (to[n] & ~bits) | (from[n] & bits);
    } else {
        for (unsigned n = 0; n < lanes_; n++)
            to[n] = (to[n] & ~(bits & active_[n])) | (from[n] & bits & active_[n]);
    }
}

// Results as numbers of the target's format.
void UsseMachine::store(const UsseInstruction& op, const Results& results) {
    const UsseOperand& o = op.target;
    const UsseFormat format = op.to;
    const unsigned width = width_of(format);
    for (unsigned c = 0; c < 4; c++) {
        if (!(op.mask >> c & 1))
            continue;
        const float* const from = results[c].data();
        if (format == UsseFormat::F32 || (o.bank == Bank::Internal && !whole(format))) {
            put(target(o, c), reinterpret_cast<const std::uint32_t*>(from));
            continue;
        }
        alignas(32) Register raw;
        if (format == UsseFormat::C10) {
            for (unsigned n = 0; n < lanes_; n++)
                raw[n] = static_cast<std::uint32_t>(static_cast<std::int32_t>(from[n])) << (10 * c);
            put(target(o, 0), raw.data(), 0x3FFu << (10 * c));
            if (c == 3) {
                for (unsigned n = 0; n < lanes_; n++)
                    raw[n] = static_cast<std::uint32_t>(static_cast<std::int32_t>(from[n])) >> 2;
                put(target(o, 1), raw.data(), 0xFF);
            }
            continue;
        }
        const std::uint32_t all = (1u << width) - 1;
        const auto [word, shift] = place_of(format, c);
        if (format == UsseFormat::F16 && op.moves_halves()) {
            for (unsigned n = 0; n < lanes_; n++)
                raw[n] = from[n] == from[n] ? to_shader_half(from[n]) : to_half(from[n]);
        } else if (format == UsseFormat::F16) {
            to_shader_halves(from, raw.data(), lanes_);
        } else {
            for (unsigned n = 0; n < lanes_; n++)
                raw[n] = static_cast<std::uint32_t>(static_cast<std::int32_t>(from[n])) & all;
        }
        if (shift) {
            for (unsigned n = 0; n < lanes_; n++)
                raw[n] <<= shift;
        }
        put(target(o, word), raw.data(), all << shift);
    }
}

UsseInstruction::Range UsseInstruction::range() const {
    const float up = whole(from) && normalize ? 1.0f / largest(from) : 1.0f;
    const float down = whole(to) && (normalize || (to == UsseFormat::C10 && from != to)) ? largest(to) : 1.0f;
    const bool fixed = to == UsseFormat::C10;
    const float most = fixed ? static_cast<float>(kMostOfTen) : largest(to);
    const float least = fixed || normalize ? -most : -most - 1;
    return {up * down, vitaemu::is_signed(to) ? least : 0.0f, most};
}

void UsseMachine::pack(const UsseInstruction& op) {
    const auto [scale, least, most] = op.range();
    for (unsigned c = 0; c < 4; c++) {
        if (!(op.mask >> c & 1))
            continue;
        float* const v = result_[c].data();
        if (op.two_sources()) {
            UsseOperand part = op.source[op.source[0].swizzle[c] >> 1];
            part.swizzle[c] = part.swizzle[c] & 1;
            load(part, op.from, c, v);
        } else {
            load(op.source[0], op.from, c, v);
        }
        if (scale != 1.0f) {
            for (unsigned n = 0; n < lanes_; n++)
                v[n] *= scale;
        }
        unsigned done = 0;
#if VITAEMU_F16C
        for (; whole(op.to) && done + 4 <= lanes_; done += 4) {  // the same steps as below
            const __m128 value = _mm_loadu_ps(v + done);
            const __m128 held = _mm_min_ps(_mm_max_ps(value, _mm_set1_ps(least)), _mm_set1_ps(most));
            _mm_storeu_ps(v + done, _mm_cvtepi32_ps(_mm_cvtps_epi32(_mm_and_ps(held, _mm_cmpord_ps(value, value)))));
        }
#endif
        if (whole(op.to)) {
            for (unsigned n = done; n < lanes_; n++) {
                const float held = std::min(std::max(least, v[n]), most);  // not a number becomes the least
                v[n] = v[n] == v[n] ? static_cast<float>(static_cast<std::int32_t>(nearest(held))) : 0.0f;
            }
        }
    }
    store(op, result_);
}

void UsseMachine::bits(const UsseInstruction& op) {
    alignas(32) Register a;
    alignas(32) Register b;
    alignas(32) Register out;
    const std::uint32_t turned = op.source[1].negate ? ~0u : 0;
    const bool halves = op.from == UsseFormat::U16;
    for (unsigned r = 0; r < op.repeat; r++) {
        const std::uint32_t* const x = words(op.source[0], r, a);
        const std::uint32_t* const y = words(op.source[1], op.source[1].bank == Bank::Immediate ? 0 : r, b);
        for (unsigned n = 0; n < lanes_; n++) {
            const std::uint32_t v = x[n];
            const std::uint32_t w = y[n] ^ turned;
            switch (op.operation) {
            case Operation::And: out[n] = v & w; break;
            case Operation::Or: out[n] = v | w; break;
            case Operation::Xor: out[n] = v ^ w; break;
            default:
                out[n] = !halves ? shifted(op.operation, v, w)
                                 : shifted_short(op.operation, v & 0xFFFF, w & 0xFFFF) |
                                       shifted_short(op.operation, v >> 16, w >> 16) << 16;
                break;
            }
        }
        put(target(op.target, r), out.data());
    }
}

void UsseMachine::load_four(const UsseOperand& o, Fours& out) const {
    alignas(32) Register scratch[2];
    const std::uint32_t* const low = words(o, 0, scratch[0]);
    const std::uint32_t* const high = o.ten ? words(o, 1, scratch[1]) : low;
    for (unsigned c = 0; c < 4; c++) {
        const bool less = c == 3 ? o.less_alpha : o.less_colour;
        for (unsigned n = 0; n < lanes_; n++) {
            const std::int32_t v =
                o.ten ? ten_of(low[n], high[n], c) : static_cast<std::int32_t>(low[n] >> (8 * c) & 255);
            out[c][n] = less ? 255 - v : v;
        }
    }
}

// Numbers that are held already to what the target takes, or lose what goes beyond a byte.
void UsseMachine::store_four(const UsseOperand& o, unsigned mask, const Fours& from) {
    alignas(32) Register raw;
    const unsigned width = o.ten ? 10 : 8;
    const std::uint32_t all = (1u << width) - 1;
    for (unsigned c = 0; c < 4; c++) {
        if (!(mask >> c & 1))
            continue;
        for (unsigned n = 0; n < lanes_; n++)
            raw[n] = (static_cast<std::uint32_t>(from[c][n]) & all) << (width * c);
        put(target(o, 0), raw.data(), all << (width * c));
        if (o.ten && c == 3) {
            for (unsigned n = 0; n < lanes_; n++)
                raw[n] = static_cast<std::uint32_t>(from[c][n]) >> 2;
            put(target(o, 1), raw.data(), 0xFF);
        }
    }
}

namespace {
// By 255, to the nearest, for any sign
std::int32_t over_255(std::int32_t v) {
    v += 127;
    return v >= 0 ? v / 255 : -((254 - v) / 255);
}
}  // namespace

// The rarer blends: of 10-bit fixed point, of three sources, or with what is not in `blend`. The
// sum of both products is divided and rounded once, then held to what the target takes.
void UsseMachine::blend_any(const UsseInstruction& op) {
    using Of = UsseInstruction::Factor::Of;
    alignas(32) Fours in[3];
    alignas(32) Fours out;
    for (unsigned k = 0; k < 3; k++)
        load_four(op.source[k], in[k]);
    const std::int32_t most = op.target.ten ? kMostOfTen : 255;
    const std::int32_t least = op.target.ten ? -kMostOfTen : 0;
    for (unsigned c = 0; c < 4; c++) {
        const auto& factors = c == 3 ? op.alpha : op.colour;
        const unsigned how = c == 3 ? op.alpha_meets : op.colour_meets;
        for (unsigned n = 0; n < lanes_; n++) {
            const auto factor = [&](const UsseInstruction::Factor& f) {
                std::int32_t v = 0;
                switch (f.of) {
                case Of::Zero: break;
                case Of::FirstColour: v = in[0][c][n]; break;
                case Of::SecondColour: v = in[1][c][n]; break;
                case Of::ThirdColour: v = in[2][c][n]; break;
                case Of::FirstAlpha: v = in[0][3][n]; break;
                case Of::SecondAlpha: v = in[1][3][n]; break;
                case Of::ThirdAlpha: v = in[2][3][n]; break;
                case Of::Saturated: v = std::min(in[0][3][n], 255 - in[1][3][n]); break;
                }
                return f.inverted ? 255 - v : v;
            };
            const std::int32_t a = in[0][c][n];
            const std::int32_t b = in[1][c][n];
            const auto met = [&] {
                if (how == 2)
                    return std::min(a, b);
                if (how == 3)
                    return std::max(a, b);
                return over_255((how == 4 ? -a : a) * factor(factors[0]) + (how == 1 ? -b : b) * factor(factors[1]));
            };
            out[c][n] = std::clamp(met(), least, most);
        }
    }
    store_four(op.target, op.mask, out);
}

// Of bytes, whole numbers that go round at 256 or are held there. Of 10-bit fixed point as a blend.
void UsseMachine::mad_four(const UsseInstruction& op) {
    alignas(32) Fours a;
    alignas(32) Fours b;
    alignas(32) Fours c;
    alignas(32) Fours out;
    load_four(op.source[0], a);
    load_four(op.source[1], b);
    load_four(op.source[2], c);
    const bool ten = op.target.ten;
    const auto bounded = [&](std::int32_t v) {
        if (ten)
            return std::clamp(v, -kMostOfTen, kMostOfTen);
        return op.held ? std::clamp(v, 0, 255) : v;
    };
    for (unsigned channel = 0; channel < 4; channel++) {
        const bool alpha = channel == 3;
        const auto& x = a[op.source[0].swizzle[channel]];
        const auto& y = b[op.source[1].swizzle[channel]];
        const bool of_first = alpha ? op.adds_first_alpha : (op.adds_colour & 1) != 0;
        const auto& z = of_first ? a[op.adds_colour == 3 ? 3 : channel] : c[op.adds_colour == 2 ? 3 : channel];
        for (unsigned n = 0; n < lanes_; n++) {
            const std::int32_t product = ten ? over_255(x[n] * y[n]) : x[n] * y[n];
            const std::int32_t v = op.source[2].negate ? product - z[n] : product + z[n];
            out[channel][n] = bounded(v);
        }
    }
    store_four(op.target, op.mask, out);
}

// Whole numbers as they are, or 10-bit fixed point
void UsseMachine::move_whole(const UsseInstruction& op) {
    if (op.from == UsseFormat::S32) {
        alignas(32) Register scratch;
        put(target(op.target, 0), words(op.source[0], 0, scratch));
        return;
    }
    for (unsigned c = 0; c < 4; c++) {
        if (op.mask >> c & 1)
            load(op.source[0], op.from, c, result_[c].data());
    }
    store(op, result_);
}

void UsseMachine::blend(const UsseInstruction& op) {
    using Of = UsseInstruction::Factor::Of;
    if (!op.blends_bytes()) {
        blend_any(op);
        return;
    }
    const auto meet = [](std::int32_t a, std::int32_t fa, std::int32_t b, std::int32_t fb,
                         unsigned how) -> std::int32_t {
        const auto times = [](std::int32_t v, std::int32_t f) { return v * f; };
        switch (how) {
        case 0: return std::min((times(a, fa) + times(b, fb) + 127) / 255, 255);
        case 1: return std::max((times(a, fa) - times(b, fb) + 127) / 255, 0);
        case 2: return std::min(a, b);
        default: return std::max(a, b);
        }
    };
    for (unsigned r = 0; r < op.repeat; r++) {
        alignas(32) Register a;
        alignas(32) Register b;
        alignas(32) Register blended;
        const std::uint32_t* const x = words(op.source[0], r, a);
        const std::uint32_t* const y = words(op.source[1], r, b);
        std::uint32_t* const to = target(op.target, r);
        std::uint32_t bits = 0;
        for (unsigned c = 0; c < 4; c++)
            bits |= op.mask >> c & 1 ? 255u << (8 * c) : 0;
        unsigned done = 0;
#if VITAEMU_F16C
        const __m128i low = _mm_set1_epi32(255);
        const __m128i rounding = _mm_set1_epi32(127);
        for (; done + 4 <= lanes_; done += 4) {  // four at once, by the same rules as below
            const __m128i first = _mm_loadu_si128(reinterpret_cast<const __m128i*>(x + done));
            const __m128i second = _mm_loadu_si128(reinterpret_cast<const __m128i*>(y + done));
            __m128i out = _mm_setzero_si128();
            for (unsigned c = 0; c < 4; c++) {
                if (!(op.mask >> c & 1))
                    continue;
                const __m128i shift = _mm_cvtsi32_si128(static_cast<int>(8 * c));
                const __m128i one = _mm_and_si128(_mm_srl_epi32(first, shift), low);
                const __m128i other = _mm_and_si128(_mm_srl_epi32(second, shift), low);
                const auto& factors = c == 3 ? op.alpha : op.colour;
                const unsigned how = c == 3 ? op.alpha_meets : op.colour_meets;
                __m128i v;
                if (how > 1) {
                    v = how == 2 ? _mm_min_epi16(one, other) : _mm_max_epi16(one, other);
                } else {
                    const auto factor = [&](const UsseInstruction::Factor& f) {
                        const auto as_it_is = [&] {
                            switch (f.of) {
                            case Of::FirstColour: return one;
                            case Of::SecondColour: return other;
                            case Of::FirstAlpha: return _mm_srli_epi32(first, 24);
                            case Of::SecondAlpha: return _mm_srli_epi32(second, 24);
                            default: return _mm_setzero_si128();
                            }
                        };
                        const __m128i of = as_it_is();
                        return f.inverted ? _mm_xor_si128(of, low) : of;
                    };
                    const __m128i fa = factor(factors[0]);
                    const __m128i fb =
                        how ? _mm_sub_epi16(_mm_setzero_si128(), factor(factors[1])) : factor(factors[1]);
                    // The sum of both products; a half more, so that the division is right for all there can be
                    const __m128i sum =
                        _mm_madd_epi16(_mm_or_si128(one, _mm_slli_epi32(other, 16)),
                                       _mm_or_si128(_mm_and_si128(fa, _mm_set1_epi32(0xFFFF)), _mm_slli_epi32(fb, 16)));
                    const __m128 more = _mm_add_ps(_mm_cvtepi32_ps(_mm_add_epi32(sum, rounding)), _mm_set1_ps(0.5f));
                    v = _mm_cvttps_epi32(_mm_mul_ps(more, _mm_set1_ps(1.0f / 255.0f)));
                    v = _mm_min_epi16(_mm_andnot_si128(_mm_srai_epi32(v, 31), v), low);
                }
                out = _mm_or_si128(out, _mm_sll_epi32(v, shift));
            }
            _mm_storeu_si128(reinterpret_cast<__m128i*>(&blended[done]), out);
        }
#endif
        for (unsigned n = done; n < lanes_; n++) {
            const std::uint32_t first = x[n];
            const std::uint32_t second = y[n];
            const auto factor = [&](const UsseInstruction::Factor& f, unsigned c) {
                const auto as_it_is = [&]() -> std::uint32_t {
                    switch (f.of) {
                    case Of::FirstColour: return first >> (8 * c) & 255;
                    case Of::SecondColour: return second >> (8 * c) & 255;
                    case Of::FirstAlpha: return first >> 24;
                    case Of::SecondAlpha: return second >> 24;
                    default: return 0;
                    }
                };
                const std::uint32_t v = as_it_is();
                return static_cast<std::int32_t>(f.inverted ? 255 - v : v);
            };
            std::uint32_t out = 0;
            for (unsigned c = 0; c < 4; c++) {
                if (!(op.mask >> c & 1))
                    continue;
                const auto& factors = c == 3 ? op.alpha : op.colour;
                const std::int32_t v = meet(static_cast<std::int32_t>(first >> (8 * c) & 255), factor(factors[0], c),
                                            static_cast<std::int32_t>(second >> (8 * c) & 255), factor(factors[1], c),
                                            c == 3 ? op.alpha_meets : op.colour_meets);
                out |= static_cast<std::uint32_t>(v) << (8 * c);
            }
            blended[n] = out;
        }
        put(to, blended.data(), bits);
    }
}

// One level for every square of 2 x 2 pixels, from its first line and column
void levels_of(const Texture& texture, const float* u, const float* v, float* levels, unsigned lanes) {
    unsigned done = 0;
    while (done + kPiece <= lanes && texture.levels_of_piece(u + done, v + done, levels + done))
        done += kPiece;
    for (unsigned n = done; n < lanes; n++) {
        const unsigned first = n & ~(1u | kBelow);
        const unsigned right = first | 1;
        const unsigned below = first | kBelow;
        levels[n] = n == first ? texture.level_between({u[first], u[right], u[below]}, {v[first], v[right], v[below]})
                               : levels[first];
    }
}

void cube_levels_of(const Texture& texture, const float* x, const float* y, const float* z, float* levels,
                    unsigned lanes) {
    for (unsigned n = 0; n < lanes; n++) {
        const unsigned first = n & ~(1u | kBelow);
        const unsigned right = first | 1;
        const unsigned below = first | kBelow;
        levels[n] = n == first
                        ? texture.cube_level_between({x[first], y[first], z[first]}, {x[right], y[right], z[right]},
                                                     {x[below], y[below], z[below]})
                        : levels[first];
    }
}

namespace {
Texture::As shown_as(UsseFormat to) {
    switch (to) {
    case UsseFormat::U8: return Texture::As::Stored;
    case UsseFormat::F16: return Texture::As::Half;
    default: return Texture::As::Float;
    }
}
}  // namespace

void UsseMachine::texture(const UsseInstruction& op, const Texture& from) {
    using Detail = UsseInstruction::Detail;
    if (op.dimension == 1 && from.height != 1)
        throw GpuUnknown("a texture of one coordinate that has more than one line");
    alignas(32) Values at[3]{};
    for (unsigned c = 0; c < op.dimension; c++)
        load(op.source[0], op.from, c, at[c].data());
    if (op.four_pixels) {  // the 32-bit pixels, then the shares as 16-bit floats, the last pixel's first
        alignas(32) Register out[6];
        for (unsigned n = 0; n < lanes_; n++) {
            const auto [pixels, shares] = from.four_pixels(at[0][n], at[1][n]);
            for (unsigned k = 0; k < 4; k++)
                out[k][n] = std::bit_cast<std::uint32_t>(pixels[k]);
            for (unsigned k = 0; k < 2; k++)
                out[4 + k][n] = to_half(shares[3 - 2 * k]) | to_half(shares[2 - 2 * k]) << 16;
        }
        for (unsigned r = 0; r < 6; r++)
            put(target(op.target, r), out[r].data());
        return;
    }
    alignas(32) Values levels{};
    if (from.asks_level()) {
        if (op.detail == Detail::Level) {
            load(op.source[2], op.from, 0, levels.data());
            for (unsigned n = 0; n < lanes_; n++)
                levels[n] = from.given_level(levels[n]);
        } else if (op.detail == Detail::Slopes) {
            // Two values across and two down; of a cube map three and three, each in four places.
            alignas(32) Values slope[2][4];
            UsseOperand down = op.source[2];
            if (op.dimension == 3) {
                const auto further = [&] {
                    if (down.bank == Bank::Internal)
                        return 1;
                    return op.from == UsseFormat::F16 ? 2 : 4;
                };
                down.reg = static_cast<std::uint8_t>(down.reg + further());
            }
            for (unsigned c = 0; c < 4; c++) {
                load(op.source[2], op.from, c, slope[0][c].data());
                if (op.dimension == 3)
                    load(down, op.from, c, slope[1][c].data());
            }
            for (unsigned n = 0; n < lanes_; n++) {
                if (op.dimension == 3) {
                    const float d[3] = {at[0][n], at[1][n], at[2][n]};
                    const float across[3] = {slope[0][0][n], slope[0][1][n], slope[0][2][n]};
                    const float under[3] = {slope[1][0][n], slope[1][1][n], slope[1][2][n]};
                    levels[n] = from.cube_level(d, across, under);
                } else if (op.dimension == 2) {
                    levels[n] = from.level(slope[0][0][n], slope[0][1][n], slope[0][2][n], slope[0][3][n]);
                } else {
                    levels[n] = from.level(slope[0][0][n], 0.0f, slope[0][1][n], 0.0f);
                }
            }
        } else {
            if (neighbours_) {
                if (op.dimension == 3) {
                    cube_levels_of(from, at[0].data(), at[1].data(), at[2].data(), levels.data(), lanes_);
                } else {
                    levels_of(from, at[0].data(), at[1].data(), levels.data(), lanes_);
                }
            }
            if (op.detail == Detail::Bias) {
                alignas(32) Values bias;
                load(op.source[2], op.from, 0, bias.data());
                for (unsigned n = 0; n < lanes_; n++)
                    levels[n] += bias[n];
            }
        }
    }
    const auto as = shown_as(op.to);
    const Texture::Share share = from.share(as, op.partial);
    alignas(32) std::uint32_t words[4][64];
    unsigned count;
    if (op.dimension == 3) {
        alignas(32) float out[4][64];
        from.sample_cube(at[0].data(), at[1].data(), at[2].data(), levels.data(), out, lanes_);
        count = from.registers(as, share, out, words, lanes_);
    } else {
        count = from.read(as, share, at[0].data(), at[1].data(), levels.data(), words, lanes_);
    }
    for (unsigned r = 0; r < count; r++)
        put(target(op.target, r), words[r]);
}

namespace {
template <class Number>
bool holds(const UsseInstruction& op, Number v) {
    const bool sign = op.sign == 0 || (op.sign == 1 ? v < 0 : v > 0);
    const bool zero = op.zero == 0 || (op.zero == 1) == (v == 0);
    return op.both ? sign && zero : sign || zero;
}

// What a test of whole numbers tests. A difference is exact; everything else is cut to the size,
// and its sign is the highest bit that is left.
std::int64_t whole_result(const UsseInstruction& op, std::uint32_t x, std::uint32_t y) {
    using Alu = UsseInstruction::Alu;
    const bool unsigned32 = op.from == UsseFormat::U32;
    const auto wide = [&](std::uint32_t v) {
        return unsigned32 ? std::int64_t{v} : std::int64_t{static_cast<std::int32_t>(v)};
    };
    std::uint32_t result;
    switch (op.alu) {
    case Alu::Difference: return wide(x) - wide(y);
    case Alu::Sum: result = x + y; break;
    case Alu::Product: result = x * y; break;
    case Alu::And: result = x & y; break;
    case Alu::Or: result = x | y; break;
    case Alu::Xor: result = x ^ y; break;
    case Alu::ShiftLeft: result = shifted(Operation::ShiftLeft, x, y); break;
    case Alu::ShiftRight: result = shifted(Operation::ShiftRight, x, y); break;
    case Alu::ShiftRightSigned: result = shifted(Operation::ShiftRightSigned, x, y); break;
    case Alu::RotateLeft: result = shifted(Operation::RotateLeft, x, y); break;
    default: result = x; break;
    }
    if (op.from == UsseFormat::S16)
        return static_cast<std::int16_t>(result);
    if (op.from == UsseFormat::U16)
        return static_cast<std::uint16_t>(result);
    return static_cast<std::int32_t>(result);
}
}  // namespace

void UsseMachine::judge(const UsseInstruction& op, unsigned channel, Register& out) const {
    using Alu = UsseInstruction::Alu;
    if (op.from == UsseFormat::F32 || op.from == UsseFormat::F16) {
        alignas(32) Values a;
        alignas(32) Values b;
        load(op.source[0], op.from, channel, a.data());
        if (op.alu != Alu::First) {
            load(op.source[1], op.from, channel, b.data());
            const auto combined = [&](float x, float y) {
                switch (op.alu) {
                case Alu::Sum: return x + y;
                case Alu::Product: return x * y;
                default: return x - y;
                }
            };
            for (unsigned n = 0; n < lanes_; n++)
                a[n] = combined(a[n], b[n]);
        }
        for (unsigned n = 0; n < lanes_; n++)
            out[n] = holds(op, a[n]) ? ~0u : 0;
        return;
    }
    if (op.from == UsseFormat::U8) {  // or 10-bit fixed point, each by itself
        alignas(32) Values v[2];
        for (unsigned k = 0; k < 2; k++)
            load(op.source[k], op.source[k].ten ? UsseFormat::C10 : UsseFormat::U8, channel, v[k].data());
        for (unsigned n = 0; n < lanes_; n++)
            out[n] = holds(op, v[0][n] - v[1][n]) ? ~0u : 0;
        return;
    }
    const unsigned width = width_of(op.from);
    const unsigned per_word = 32 / width;
    const std::uint32_t all = width == 32 ? ~0u : (1u << width) - 1;
    alignas(32) Register scratch[2];
    const std::uint32_t* in[2];
    unsigned shift[2];
    for (unsigned k = 0; k < 2; k++) {
        const unsigned element = op.source[k].swizzle[channel];
        in[k] = words(op.source[k], element / per_word, scratch[k]);
        shift[k] = element % per_word * width;
    }
    const bool is_short = op.from == UsseFormat::S16;
    for (unsigned n = 0; n < lanes_; n++) {
        std::uint32_t x = in[0][n] >> shift[0] & all;
        std::uint32_t y = in[1][n] >> shift[1] & all;
        if (is_short) {
            x = static_cast<std::uint32_t>(static_cast<std::int16_t>(x));
            y = static_cast<std::uint32_t>(static_cast<std::int16_t>(y));
        }
        out[n] = holds(op, whole_result(op, x, y)) ? ~0u : 0;
    }
}

void UsseMachine::test(const UsseInstruction& op) {
    alignas(32) Register out;
    judge(op, 0, out);
    put(predicate_[op.predicate].data(), out.data());
}

void UsseMachine::compare_mask(const UsseInstruction& op) {
    alignas(32) std::array<Register, 4> met{};
    for (unsigned c = 0; c < op.channels; c++)
        judge(op, c, met[c]);
    // Of floats two registers are written, or an internal one with its four channels.
    const bool floats = op.channels == 4;
    const bool internal = op.target.bank == Bank::Internal;
    if (op.marks == UsseInstruction::Marks::Bytes) {
        for (unsigned n = 0; n < lanes_; n++) {
            met[0][n] &= 0xFF;
            if (floats)
                met[0][n] |= (met[1][n] & 0xFF00) | (met[2][n] & 0xFF'0000) | (met[3][n] & 0xFF00'0000);
        }
        put(target(op.target, 0), met[0].data());
        met[1].fill(0);
        if (floats && !internal)
            put(target(op.target, 1), met[1].data());
        return;
    }
    const bool halves = op.from == UsseFormat::F16 && !internal;
    if (op.marks == UsseInstruction::Marks::One) {
        const auto one = [&]() -> std::uint32_t {  // the number 1, as what is written has it
            if (halves)
                return 0x3C00'3C00;
            return floats ? 0x3F80'0000 : 1;
        }();
        for (Register& channel : met) {
            for (unsigned n = 0; n < lanes_; n++)
                channel[n] &= one;
        }
    }
    const unsigned written = floats && !halves && !internal ? 2 : op.channels;
    for (unsigned c = 0; c < written; c++)
        put(target(op.target, halves ? c / 2 : c), met[c].data(), halves ? 0xFFFFu << (c % 2 * 16) : ~0u);
}

void UsseMachine::select(const UsseInstruction& op) {
    // Elements of 8 or 16 bits; a 32-bit number is chosen byte by byte, all of them by one test.
    const unsigned width = op.from == UsseFormat::S16 ? 16 : 8;
    const unsigned count = 32 / width;
    const bool words32 = op.from == UsseFormat::S32;
    alignas(32) Register scratch[3];
    alignas(32) Register out;
    const std::uint32_t* const test_in = words(op.source[0], 0, scratch[0]);
    const std::uint32_t* const x = words(op.source[1], 0, scratch[1]);
    const std::uint32_t* const y = words(op.source[2], 0, scratch[2]);
    std::uint32_t bits = 0;
    for (unsigned e = 0; e < count; e++)
        bits |= op.mask >> e & 1 ? ((width == 16 ? 0xFFFFu : 0xFFu) << (e * width)) : 0;
    for (unsigned n = 0; n < lanes_; n++) {
        std::uint32_t result = 0;
        for (unsigned e = 0; e < count; e++) {
            const std::uint32_t element = (width == 16 ? 0xFFFFu : 0xFFu) << (e * width);
            std::int64_t tested;
            if (op.by_byte) {
                tested = test_in[n] >> (words32 ? 0 : 8 * e) & 0xFF;
            } else if (words32) {
                tested = static_cast<std::int32_t>(test_in[n]);
            } else if (width == 16) {
                tested = static_cast<std::int16_t>(test_in[n] >> (e * 16));
            } else {
                tested = test_in[n] >> (e * 8) & 0xFF;
            }
            result |= (holds(op, tested) ? x[n] : y[n]) & element;
        }
        out[n] = result;
    }
    put(target(op.target, 0), out.data(), bits);
}

// Each half by itself; no more than 16 bits of a result are kept.
void UsseMachine::mad_short(const UsseInstruction& op) {
    alignas(32) Register a;
    alignas(32) Register b;
    alignas(32) Register c;
    alignas(32) Register out;
    const std::uint32_t* const x = words(op.source[0], 0, a);
    const std::uint32_t* const y = words(op.source[1], 0, b);
    const std::uint32_t* const z = words(op.source[2], 0, c);
    const std::uint32_t of_y = op.offset & 0xFFFF;
    const std::uint32_t of_z = op.offset >> 16;
    for (unsigned n = 0; n < lanes_; n++) {
        const auto half = [&](unsigned shift) {
            const std::uint32_t more = z[n] >> shift & of_z;
            return ((x[n] >> shift & 0xFFFF) * (y[n] >> shift & of_y) + (op.source[2].negate ? 0u - more : more)) &
                   0xFFFF;
        };
        out[n] = half(0) | half(16) << 16;
    }
    put(target(op.target, 0), out.data());
}

void UsseMachine::mad_whole(const UsseInstruction& op) {
    alignas(32) Register scratch[3];
    alignas(32) Register out;
    const std::uint32_t* const x = words(op.source[0], 0, scratch[0]);
    const std::uint32_t* const y = words(op.source[1], 0, scratch[1]);
    const std::uint32_t* const z = words(op.source[2], 0, scratch[2]);
    if (op.operation == Operation::Mad32) {
        for (unsigned n = 0; n < lanes_; n++) {
            const std::uint32_t b = op.source[1].negate ? 0u - y[n] : y[n];
            const std::uint32_t c = op.source[2].negate ? 0u - z[n] : z[n];
            out[n] = (op.high ? (x[n] >> 16) * b << 16 : (x[n] & 0xFFFF) * b) + c;
        }
    } else {
        const unsigned first = op.high ? 16 : 0;
        const unsigned second = op.second_high ? 16 : 0;
        for (unsigned n = 0; n < lanes_; n++) {
            std::uint32_t a = x[n] >> first & 0xFFFF;
            std::uint32_t b = y[n] >> second & 0xFFFF;
            if (op.is_signed) {
                a = static_cast<std::uint32_t>(static_cast<std::int16_t>(a));
                b = static_cast<std::uint32_t>(static_cast<std::int16_t>(b));
            }
            out[n] = a * b + z[n];
        }
    }
    put(target(op.target, 0), out.data());
}

// The memory that is each instance's own: what else reads it is not known, so it is kept here,
// and reading what was not written stops.
void UsseMachine::local_memory(const UsseInstruction& op) {
    alignas(32) Register scratch[3];
    const std::uint32_t* const base = words(op.source[0], 0, scratch[0]);
    const std::uint32_t* const offset = words(op.source[1], 0, scratch[1]);
    const bool store = op.operation == UsseInstruction::Operation::Store;
    const std::uint32_t* const value = store ? words(op.source[2], 0, scratch[2]) : nullptr;
    Register out{};
    for (unsigned n = 0; n < lanes_; n++) {
        if (!all_ && !active_[n])
            continue;
        const std::uint32_t at = offset[n] & 0xFFFF;
        const std::uint32_t part = offset[n] >> 16;
        const bool counts = !counts_ || (*counts_)[n];
        if (!counts && (at + 4 > part || at % 4 || base[n] % 4))
            continue;
        if (at + 4 > part || at % 4 || base[n] % 4) {
            throw GpuUnknown("an address in local memory: " + std::to_string(base[n]) + " and " + std::to_string(at) +
                             " of " + std::to_string(part));
        }
        const std::uint64_t key = std::uint64_t{base[n] + at} << 8 | n;
        if (store) {
            local_[key] = value[n];
            continue;
        }
        const auto held = local_.find(key);
        if (held == local_.end() && !counts)
            continue;
        if (held == local_.end())
            throw GpuUnknown("local memory that is read before it is written");
        out[n] = held->second;
    }
    if (!store)
        put(target(op.target, 0), out.data());
}

void UsseMachine::load_memory(const UsseInstruction& op) {
    if (op.local) {
        local_memory(op);
        return;
    }
    if (!memory_)
        throw GpuUnknown("a pixel program that reads memory");
    alignas(32) Register scratch[2];
    std::array<Register, 16> out{};
    const std::uint32_t* const from = words(op.source[0], 0, scratch[0]);
    const std::uint32_t* const by = words(op.source[1], 0, scratch[1]);
    for (unsigned n = 0; n < lanes_; n++) {
        if (!all_ && !active_[n])
            continue;
        const std::uint32_t at = from[n] + (op.by_half ? by[n] & 0xFFFF : by[n]) + op.offset;
        std::uint32_t loaded[16] = {};
        try {
            memory_->read(at, loaded, op.channels * 4u);
        } catch (const GpuFault&) {
            if (!counts_ || (*counts_)[n])
                throw;
            std::fill_n(loaded, op.channels, 0u);
        }
        for (const Write& before : writes_) {  // of its own
            for (unsigned b = 0; b < before.size && before.lane == n; b++) {
                if (const std::uint32_t byte = before.at + b - at; byte < op.channels * 4u)
                    reinterpret_cast<std::uint8_t*>(loaded)[byte] = static_cast<std::uint8_t>(before.value >> (8 * b));
            }
        }
        for (unsigned w = 0; w < op.channels; w++)
            out[w][n] = loaded[w];
    }
    for (unsigned w = 0; w < op.channels; w++)
        put(target(op.target, w), out[w].data());
}

void UsseMachine::store_memory(const UsseInstruction& op) {
    alignas(32) Register scratch[3];
    const std::uint32_t* const from = words(op.source[0], 0, scratch[0]);
    const std::uint32_t* const by = words(op.source[1], 0, scratch[1]);
    const std::uint32_t* const value = words(op.source[2], 0, scratch[2]);
    for (unsigned n = 0; n < lanes_; n++) {
        if (all_ || active_[n])
            writes_.push_back({from[n] + by[n], value[n], op.channels, static_cast<std::uint8_t>(n)});
    }
}

namespace {
float settled(float v) { return v == v ? v : std::bit_cast<float>(kNotANumber); }
// 0 with its sign for what is smaller than a normal number.
float flushed(float v) { return std::bit_cast<std::uint32_t>(v) & 0x7F80'0000 ? v : std::copysign(0.0f, v); }
// 0 is above -0. If one is not a number it is the other, and b if both are none.
float smaller_of(float a, float b) {
    a = flushed(a);
    b = flushed(b);
    if (a != a)
        return b;
    if (b != b)
        return a;
    if (a == b)
        return std::signbit(a) ? a : b;
    return a < b ? a : b;
}
float larger_of(float a, float b) {
    a = flushed(a);
    b = flushed(b);
    if (a != a)
        return b;
    if (b != b)
        return a;
    if (a == b)
        return std::signbit(a) ? b : a;
    return a > b ? a : b;
}
}  // namespace

// What works on floats: gives its results, and does not store them yet.
void UsseMachine::compute(const UsseInstruction& op) {
    const unsigned lanes = lanes_;
    const bool chip = op.from == UsseFormat::F32;  // 16-bit floats are worked out in full, and rounded
    alignas(32) Values a;
    alignas(32) Values b;
    alignas(32) Values c;
    if (op.operation == Operation::Dot && chip) {
        Results x;
        Results y;
        for (unsigned channel = 0; channel < op.channels; channel++) {
            load(op.source[0], op.from, channel, x[channel].data());
            load(op.source[1], op.from, channel, y[channel].data());
        }
        for (unsigned n = 0; n < lanes; n++) {
            const float p[4] = {x[0][n], x[1][n], x[2][n], x[3][n]};
            const float q[4] = {y[0][n], y[1][n], y[2][n], y[3][n]};
            c[n] = chip::sum_of_products(p, q, op.channels);
        }
        result_.fill(c);
        return;
    }
    if (op.operation == Operation::Dot) {
        c.fill(0.0f);
        for (unsigned channel = 0; channel < op.channels; channel++) {
            load(op.source[0], op.from, channel, a.data());
            load(op.source[1], op.from, channel, b.data());
            for (unsigned n = 0; n < lanes; n++)
                c[n] += a[n] * b[n];
        }
        for (float& v : c)
            v = settled(v);
        result_.fill(c);
        return;
    }
    for (unsigned channel = 0; channel < 4; channel++) {
        if (op.single ? channel != 0 : !(op.mask >> channel & 1))
            continue;
        float* const out = result_[channel].data();
        const auto operand = [&](unsigned n, Values& to) { load(op.source[n], op.from, channel, to.data()); };
        operand(0, a);
        switch (op.operation) {
        case Operation::Mad:
            operand(1, b);
            operand(2, c);
            for (unsigned n = 0; n < lanes; n++)
                out[n] = chip ? chip::sum(chip::product(a[n], b[n]), c[n]) : settled(a[n] * b[n] + c[n]);
            break;
        case Operation::Mul:
            operand(1, b);
            for (unsigned n = 0; n < lanes; n++)
                out[n] = chip ? chip::product(a[n], b[n]) : settled(a[n] * b[n]);
            break;
        case Operation::Add:
            operand(1, b);
            for (unsigned n = 0; n < lanes; n++)
                out[n] = chip ? chip::sum(a[n], b[n]) : settled(a[n] + b[n]);
            break;
        case Operation::Fraction:
            operand(1, b);
            for (unsigned n = 0; n < lanes; n++)
                out[n] = chip ? chip::sum(a[n], -std::floor(flushed(b[n]))) : settled(a[n] - std::floor(flushed(b[n])));
            break;
        case Operation::Min:
            operand(1, b);
            for (unsigned n = 0; n < lanes; n++)
                out[n] = smaller_of(a[n], b[n]);
            break;
        case Operation::Max:
            operand(1, b);
            for (unsigned n = 0; n < lanes; n++)
                out[n] = larger_of(a[n], b[n]);
            break;
        case Operation::SlopeX:  // one for each group of 2 x 2 pixels: of its upper line, of its left column
        case Operation::SlopeY: {
            // Of what is no pixels, four that follow each other are a group.
            const unsigned across = 1;
            const unsigned down = neighbours_ ? kBelow : 2;
            const unsigned step = op.operation == Operation::SlopeX ? across : down;
            for (unsigned n = 0; n < lanes; n++) {
                const unsigned first = n & ~(across | down);
                if (first + step >= lanes_) {
                    out[n] = 0.0f;
                } else {
                    out[n] = chip ? chip::sum(a[first + step], -a[first]) : settled(a[first + step] - a[first]);
                }
            }
            break;
        }
        case Operation::Reciprocal:
            for (unsigned n = 0; n < lanes; n++)
                out[n] = chip ? chip::reciprocal(a[n]) : settled(1.0f / a[n]);
            break;
        case Operation::ReciprocalRoot:
            for (unsigned n = 0; n < lanes; n++) {
                out[n] =
                    chip ? chip::reciprocal_root(a[n])
                         : settled(1.0f /
                                   std::sqrt(flushed(
                                       a[n])));  // the library's, where it is not an instruction, sees what is smaller
            }
            break;
        case Operation::Log2:
            for (unsigned n = 0; n < lanes; n++)
                out[n] = chip ? chip::log2(a[n]) : settled(log2_of(a[n]));
            break;
        case Operation::Exp2:
            for (unsigned n = 0; n < lanes; n++)
                out[n] = chip ? chip::exp2(a[n]) : settled(exp2_of(a[n]));
            break;
        case Operation::Choose:
            operand(1, b);
            operand(2, c);
            if (op.by_byte)
                load(op.source[0], UsseFormat::U8, channel, a.data());
            for (unsigned n = 0; n < lanes; n++)
                out[n] = holds(op, a[n]) ? b[n] : c[n];
            break;
        default: std::copy_n(a.data(), lanes, out); break;
        }
    }
    if (op.single) {
        for (unsigned channel = 1; channel < 4; channel++)
            result_[channel] = result_[0];
    }
}

void UsseMachine::step(const UsseProgram& program, std::size_t number, const std::vector<const Texture*>& textures) {
    const UsseInstruction& op = program.instructions[number];
    const UsseEights* const eights =
        program.eights.empty() || !program.eights[number].kernel ? nullptr : &program.eights[number];
    if (eights) {  // up to seven lanes more than there are, which nobody looks at
        eights->kernel(reinterpret_cast<std::byte*>(this), *eights, all_ || eights->apart ? nullptr : active_.data(),
                       (lanes_ + 7) & ~7u);
        if (!eights->apart)
            return;
    }
    switch (op.operation) {
    case Operation::Pack: {
        pack(op);
        return;
    }
    case Operation::Blend: {
        blend(op);
        return;
    }
    case Operation::Texture: {
        texture(op, *textures[op.texture]);
        return;
    }
    case Operation::And:
    case Operation::Or:
    case Operation::Xor:
    case Operation::ShiftLeft:
    case Operation::RotateLeft:
    case Operation::ShiftRight:
    case Operation::ShiftRightSigned: {
        bits(op);
        return;
    }
    case Operation::Test: {
        test(op);
        return;
    }
    case Operation::CompareMask: {
        compare_mask(op);
        return;
    }
    case Operation::Select: {
        select(op);
        return;
    }
    case Operation::MadShort: {
        mad_short(op);
        return;
    }
    case Operation::MadFour: {
        mad_four(op);
        return;
    }
    case Operation::Move:
        if (whole(op.from)) {
            move_whole(op);
            return;
        }
        break;
    case Operation::Load: {
        load_memory(op);
        return;
    }
    case Operation::Store: {
        op.local ? local_memory(op) : store_memory(op);
        return;
    }
    case Operation::Gather: {
        gather(op);
        return;
    }
    case Operation::Scatter: {
        scatter(op);
        return;
    }
    case Operation::Depth: {
        alignas(32) Register scratch;
        put(depth_.data(), words(op.source[0], 0, scratch));
        marked_ = true;
        for (unsigned n = 0; n < lanes_; n++) {
            if (all_ || active_[n])
                deep_[n] = ~0u;
        }
        return;
    }
    case Operation::Mad32:
    case Operation::Mad16: {
        mad_whole(op);
        return;
    }
    default: break;
    }
    if (!eights) {
        compute(op);
        if (op.with_next)
            held_ = result_;
    }
    if (op.with_next) {
        pending_ = &op;
        return;
    }
    if (pending_)
        store(*pending_, held_);
    pending_ = nullptr;
    store(op, result_);
}

void UsseMachine::count(const UsseInstruction& op, unsigned come) const {
    if (op.operation != Operation::Gather && op.operation != Operation::Scatter)  // which are none of the chip's
        ran_->instructions += come;
    if (op.operation == Operation::Load && !op.local)
        ran_->loads += std::uint64_t{come} * op.channels;
}

// The lanes can be at different places: those furthest behind go on first, together, so that
// they meet again after a branch or a loop.
void UsseMachine::run_apart(const UsseProgram& program, const std::vector<const Texture*>& textures) {
    std::array<std::uint32_t, kLanes> at{};
    const auto size = static_cast<std::uint32_t>(program.instructions.size());
    constexpr unsigned kLongest = 1 << 20;
    for (unsigned steps = 0; steps < kLongest; steps++) {
        const std::uint32_t now = *std::min_element(at.begin(), at.begin() + lanes_);
        if (now >= size)
            return;
        const UsseInstruction& op = program.instructions[now];
        bool all = true;
        bool any = false;
        unsigned come = 0;
        for (unsigned n = 0; n < lanes_; n++) {
            const bool here = at[n] == now;
            const bool takes_part =
                here && (op.when < 0 || (predicate_[static_cast<std::uint8_t>(op.when)][n] != 0) != op.unless);
            active_[n] = takes_part ? ~0u : 0;
            all &= takes_part;
            any |= takes_part;
            if (here)
                at[n] = takes_part && op.operation == Operation::Branch ? op.offset : now + 1;
            come += here && counts(n);
        }
        if (ran_)
            count(op, come);
        if (op.operation == Operation::Kill) {
            marked_ = true;
            for (unsigned n = 0; n < lanes_; n++)
                killed_[n] |= active_[n];
        }
        if (op.operation == Operation::Branch || op.operation == Operation::Kill || !any)
            continue;
        all_ = all;
        step(program, now, textures);
    }
    throw GpuUnknown("a shader that does not come to an end");
}

void UsseMachine::run_code(const UsseTranslation& translation, const std::uint8_t* code) {
    translation.memory->enter(this, 4 * at_once(lanes_), code);
}

// The same as run_apart, piece by piece. No lane comes in, and none leaves, in the middle of one.
void UsseMachine::run_pieces(const UsseProgram& program, const UsseTranslation& translation,
                             const std::vector<const Texture*>& textures) {
    alignas(32) Register at{};  // where each lane is, unless all are at `now`
    const auto size = static_cast<std::uint32_t>(program.instructions.size());
    const unsigned wide = at_once(lanes_);
    constexpr unsigned kLongest = 1 << 20;
    bool together = true;
    std::uint32_t now = 0;
    for (unsigned steps = 0; steps < kLongest;) {
        if (!together) {
            const auto [least, most] = std::minmax_element(at.begin(), at.begin() + lanes_);
            now = *least;
            together = *least == *most;
        }
        if (now >= size)
            return;
        const UsseTranslation::Piece& piece = translation.pieces[translation.piece_of[now]];
        steps += piece.end - piece.first;
        if (piece.code[0]) {
            unsigned come = 0;
            for (unsigned n = 0; n < lanes_ && ran_; n++)
                come += (together || at[n] == now) && counts(n);
            for (std::uint32_t n = now; n < piece.end && ran_; n++)
                count(program.instructions[n], come);
            if (!together) {
                for (unsigned n = 0; n < wide; n++) {
                    active_[n] = at[n] == now ? ~0u : 0;
                    at[n] = at[n] == now ? piece.end : at[n];
                }
            }
            run_code(translation, piece.code[!together]);
            now = piece.end;
            continue;
        }
        const UsseInstruction& op = program.instructions[now];
        const bool branches = op.operation == Operation::Branch;
        unsigned come = 0;
        if (together && op.when < 0) {
            for (unsigned n = 0; n < lanes_ && ran_; n++)
                come += counts(n);
            if (ran_)
                count(op, come);
            if (op.operation == Operation::Kill) {
                marked_ = true;
                std::fill_n(killed_.begin(), lanes_, ~0u);
            } else if (!branches) {
                all_ = true;
                step(program, now, textures);
            }
            now = branches ? op.offset : now + 1;
            continue;
        }
        bool all = true;
        bool any = false;
        for (unsigned n = 0; n < lanes_; n++) {
            const bool here = together || at[n] == now;
            const bool takes_part =
                here && (op.when < 0 || (predicate_[static_cast<std::uint8_t>(op.when)][n] != 0) != op.unless);
            active_[n] = takes_part ? ~0u : 0;
            all &= takes_part;
            any |= takes_part;
            if (here)
                at[n] = takes_part && branches ? op.offset : now + 1;
            come += here && counts(n);
        }
        if (ran_)
            count(op, come);
        together = together && !branches;
        if (op.operation == Operation::Kill) {
            marked_ = true;
            for (unsigned n = 0; n < lanes_; n++)
                killed_[n] |= active_[n];
        } else if (!branches && any) {
            all_ = all;
            step(program, now, textures);
        }
        now++;
    }
    throw GpuUnknown("a shader that does not come to an end");
}

void UsseMachine::run(const UsseProgram& program, Uniforms& secondary, const std::vector<const Texture*>& textures,
                      unsigned lanes, GpuView* memory, bool neighbours, const Register* counts) {
    const FlushDenormals flush;
    secondary_ = &secondary;
    counts_ = counts;
    memory_ = memory;
    lanes_ = lanes;
    all_ = true;
    neighbours_ = neighbours && lanes % kPiece == 0;
    pending_ = nullptr;
    if (!local_.empty())
        local_.clear();
    writes_.clear();
    const unsigned wide = at_once(lanes);  // what is looked at of a register
    if (std::exchange(marked_, false)) {
        killed_.fill(0);
        deep_.fill(0);
    }
    marked_ = program.marks;
    const UsseTranslation* const translation =
        translated_by_default && program.runs ? program.runs->again(program) : nullptr;
    const auto fill_sames = [&](bool registers_only) {
        for (std::size_t n = 0; n < program.sames.size(); n++) {
            if (program.sames[n].is_register || !registers_only) {
                same_[n].fill(program.sames[n].is_register ? secondary[program.sames[n].value]
                                                           : program.sames[n].value);
            }
        }
    };
    if (ran_) {
        unsigned many = 0;
        for (unsigned n = 0; n < lanes; n++)
            many += this->counts(n);
        ran_->lanes += many;
        const bool all_of = !program.splits || (translation && translation->whole);  // each lane runs all of it
        for (std::size_t n = 0; n < program.instructions.size() && all_of; n++)
            count(program.instructions[n], many);
    }
    if (translation && translation->whole) {
        fill_sames(true);
        run_code(*translation, translation->pieces[0].code[0]);
        return;
    }
    for (unsigned n = 0; n < std::min(program.temporaries, kRegisters); n++)
        std::fill_n(temporary[n].begin(), wide, 0u);
    for (unsigned k = 0; k < 2 && program.reaches; k++)
        std::fill_n(temporary[kUsseIndexes + k].begin(), wide, 0u);
    if (program.internals) {
        for (auto& reg : internal_) {
            for (Values& channel : reg)
                std::fill_n(channel.begin(), wide, 0.0f);
        }
    }
    fill_sames(false);
    if (program.splits) {
        for (Register& p : predicate_)
            p.fill(0);
        translation ? run_pieces(program, *translation, textures) : run_apart(program, textures);
        all_ = true;
        return;
    }
    if (translation) {
        for (const UsseTranslation::Piece& piece : translation->pieces)
            piece.code[0] ? run_code(*translation, piece.code[0]) : step(program, piece.first, textures);
        return;
    }
    if (program.direct) {
        for (const UsseEights& step : program.steps)
            step.kernel(reinterpret_cast<std::byte*>(this), step, nullptr, wide);
        return;
    }
    for (std::size_t n = 0; n < program.instructions.size(); n++)
        step(program, n, textures);
}

}  // namespace vitaemu
