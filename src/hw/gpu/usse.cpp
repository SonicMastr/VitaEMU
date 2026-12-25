#include "hw/gpu/usse.h"

#include "hw/gpu/chip_floats.h"
#include "hw/gpu/lanes.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <utility>

#if defined(_M_X64) || defined(__x86_64__)
#include <immintrin.h>
#define VITAEMU_F16C 1
#endif

namespace vitaemu {

namespace {
using Operation = UsseInstruction::Operation;
using Bank = UsseOperand::Bank;

// What the numbers of the constants stand for: a 32-bit float takes its first part from the
// first word and its second part from the second; four 16-bit floats are both words.
constexpr std::uint32_t kConstants[64][2] = {
    {0x00000000, 0x00000000}, {0x00000000, 0x3f800000}, {0x3f800000, 0x00000000}, {0x3f800000, 0x3f800000}, {0x40000000, 0x40800000},
    {0x41000000, 0x41800000}, {0x42000000, 0x42800000}, {0x43000000, 0x43800000}, {0x44000000, 0x44800000}, {0x45000000, 0x45800000},
    {0x46000000, 0x46800000}, {0x47000000, 0x47800000}, {0x3f000000, 0x3e800000}, {0x3e000000, 0x3d800000}, {0x3d000000, 0x3c800000},
    {0x3c000000, 0x3b800000}, {0x3b000000, 0x3a800000}, {0x3a000000, 0x39800000}, {0x39000000, 0x38800000}, {0x38000000, 0x37800000},
    {0x402df854, 0x3ebc5ab2}, {0x3fb504f3, 0x3f3504f3}, {0x40490fdb, 0x3fc90fdb}, {0x3f490fdb, 0x3ec90fdb}, {0x40c90fdb, 0x41490fdb},
    {0x41c90fdb, 0x00000000}, {0x37800000, 0x38000000}, {0x37800080, 0x38000100}, {0x35d00d01, 0x37b60b61}, {0x39888889, 0x3b2aaaab},
    {0x3caaaaab, 0x3e000000}, {0x3f000000, 0x3f800000}, {0x00000000, 0x3c000000}, {0x00000000, 0x00000000}, {0x3c003c00, 0x3c003c00},
    {0x44004000, 0x4c004800}, {0x54005000, 0x5c005800}, {0x64006000, 0x6c006800}, {0x74007000, 0x00007800}, {0x34003800, 0x2c003000},
    {0x24002800, 0x1c002000}, {0x14001800, 0x0c001000}, {0x04000800, 0x00000000}, {0x35e2416f, 0x00000000}, {0x39a83da8, 0x00000000},
    {0x3e484248, 0x36483a48}, {0x4a484648, 0x00004e48}, {0x00000000, 0x00000000}, {0x00000000, 0x19550c44}, {0x30002555, 0x3c003800},
    {0x00000000, 0x00000000}, {0x00000000, 0x00000000}, {0x00000000, 0x00000000}, {0x00000000, 0x00000000}, {0x00000000, 0x00000000},
    {0x00000000, 0x00000000}, {0xffffffff, 0x00000000}, {0xffffffff, 0x00000000}, {0xffffffff, 0x00000000}, {0xffffffff, 0x00000000},
    {0x7fff7fff, 0x00000000}, {0x7fff7fff, 0x00000000}, {0x7fff7fff, 0x00000000}, {0x7fff7fff, 0x00000000}};

#if VITAEMU_F16C
const bool kConverts = [] {  // the processor has instructions for 16-bit floats, and the system keeps their registers
    int info[4];
    __cpuid(info, 1);
    const int needed = 1 << 29 | 1 << 28 | 1 << 27;
    return (info[2] & needed) == needed && (_xgetbv(0) & 6) == 6;
}();
#endif

// What a format's whole numbers go up to.
float largest(UsseFormat format) {
    switch (format) {
    case UsseFormat::U8:
        return 255.0f;
    case UsseFormat::S8:
        return 127.0f;
    case UsseFormat::U16:
        return 65535.0f;
    case UsseFormat::S16:
        return 32767.0f;
    case UsseFormat::C10:  // what 1.0 is
        return 255.0f;
    default:
        return 1.0f;
    }
}
bool whole(UsseFormat format) { return format != UsseFormat::F16 && format != UsseFormat::F32; }
bool is_signed(UsseFormat format) { return format == UsseFormat::S8 || format == UsseFormat::S16 || format == UsseFormat::C10; }
unsigned width_of(UsseFormat format) {
    if (format == UsseFormat::C10)
        return 10;
    return format == UsseFormat::U8 || format == UsseFormat::S8 ? 8 : format == UsseFormat::F32 || format == UsseFormat::S32 || format == UsseFormat::U32 ? 32 : 16;
}
// Where a channel of a narrow format is: in which register, from which bit. Not of 10-bit fixed
// point, whose fourth is in two registers: the four lie one behind the other in 40 bits.
struct Place {
    unsigned word, shift;
};
Place place_of(UsseFormat format, unsigned channel) {
    const unsigned width = width_of(format), each = 32 / width;
    return {channel / each, channel % each * width};
}
}  // namespace

float from_half(std::uint32_t half) {
    const std::uint32_t sign = (half & 0x8000) << 16, exponent = half >> 10 & 31, fraction = half & 1023;
    if (exponent == 31)
        return std::bit_cast<float>(sign | 0x7F80'0000 | fraction << 13 | (fraction ? 0x0040'0000 : 0));
    if (exponent == 0) {
        const float small = static_cast<float>(fraction) * (1.0f / 16777216.0f);
        return sign ? -small : small;
    }
    return std::bit_cast<float>(sign | (exponent + 112) << 23 | fraction << 13);
}

std::uint32_t to_half(float value) {  // to the nearest, and to the even one of two
    const std::uint32_t bits = std::bit_cast<std::uint32_t>(value), sign = bits >> 16 & 0x8000, rest = bits & 0x7FFF'FFFF;
    if (rest > 0x7F80'0000)
        return sign | 0x7E00 | (rest >> 13 & 0x1FF);
    if (rest >= 0x477F'F000)
        return sign | 0x7C00;
    const auto round = [](std::uint32_t v, unsigned shift) {
        const std::uint32_t half = 1u << (shift - 1), kept = v >> shift, lost = v & ((1u << shift) - 1);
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
    const std::uint32_t half = to_half(value), sign = half & 0x8000;
    const bool beyond = (half & 0x7FFF) == 0x7C00 && std::isfinite(value) && std::abs(value) >= 65536.0f;
    return value != value ? sign | 0x7FFF : beyond ? sign | 0x7BFF : half;
}

void from_halves(const std::uint32_t* words, unsigned half, float* out, unsigned count) {
    unsigned n = 0;
#if VITAEMU_F16C
    if (eights()) {
        const __m128i shift = _mm_cvtsi32_si128(half ? 16 : 0), low = _mm_set1_epi32(0xFFFF);
        for (; n + 8 <= count; n += 8) {
            const __m128i a = _mm_and_si128(_mm_srl_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i*>(words + n)), shift), low);
            const __m128i b = _mm_and_si128(_mm_srl_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i*>(words + n + 4)), shift), low);
            _mm256_storeu_ps(out + n, _mm256_cvtph_ps(_mm_packus_epi32(a, b)));
        }
        _mm256_zeroupper();
    }
#endif
    for (; n < count; n++)
        out[n] = from_half(words[n] >> (half ? 16 : 0) & 0xFFFF);
}

void to_halves(const float* values, std::uint32_t* out, unsigned count) {
    unsigned n = 0;
#if VITAEMU_F16C
    if (eights()) {
        for (; n + 8 <= count; n += 8) {
            const __m128i halves = _mm256_cvtps_ph(_mm256_loadu_ps(values + n), 0);
            _mm_storeu_si128(reinterpret_cast<__m128i*>(out + n), _mm_unpacklo_epi16(halves, _mm_setzero_si128()));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(out + n + 4), _mm_unpackhi_epi16(halves, _mm_setzero_si128()));
        }
        _mm256_zeroupper();
    }
#endif
    for (; n < count; n++)
        out[n] = to_half(values[n]);
}

void to_shader_halves(const float* values, std::uint32_t* out, unsigned count) {
    to_halves(values, out, count);
    for (unsigned n = 0; n < count; n++)
        if ((out[n] & 0x7C00) == 0x7C00)
            out[n] = to_shader_half(values[n]);
}

namespace {
constexpr std::int32_t kMostOfTen = 510;  // no number of 10-bit fixed point counts for more, with either sign
std::int32_t ten_of(std::uint32_t low, std::uint32_t high, unsigned channel) {
    const std::uint32_t v = channel == 3 ? low >> 30 | high << 2 : low >> (10 * channel);
    return std::clamp(static_cast<std::int32_t>(v << 22) >> 22, -kMostOfTen, kMostOfTen);
}
// The nearest whole number, the even one of two.
float nearest(float v) { return std::nearbyint(v); }
// Every bit is gone after as many steps as there are; what is signed leaves its sign.
std::uint32_t shifted(Operation operation, std::uint32_t v, std::uint32_t by) {
    switch (operation) {
    case Operation::ShiftLeft:
        return by > 31 ? 0 : v << by;
    case Operation::RotateLeft:
        return std::rotl(v, static_cast<int>(by & 31));
    case Operation::ShiftRight:
        return by > 31 ? 0 : v >> by;
    default:
        return static_cast<std::uint32_t>(static_cast<std::int32_t>(v) >> std::min(by, 31u));
    }
}
// The same of 16 bits.
std::uint32_t shifted_short(Operation operation, std::uint32_t v, std::uint32_t by) {
    switch (operation) {
    case Operation::RotateLeft:
        return std::rotl(static_cast<std::uint16_t>(v), static_cast<int>(by & 15));
    case Operation::ShiftRightSigned:
        return shifted(operation, static_cast<std::uint32_t>(static_cast<std::int16_t>(v)), by) & 0xFFFF;
    default:
        return shifted(operation, v, by) & 0xFFFF;
    }
}
}  // namespace

std::uint32_t UsseMachine::same_word(const UsseOperand& o, unsigned offset) {
    return o.bank == Bank::Constant ? kConstants[o.reg & 63][offset & 1] : o.value;
}

const std::uint32_t* UsseMachine::words(const UsseOperand& o, unsigned offset, Register& scratch) const {
    const unsigned reg = o.reg + offset;
    switch (o.bank) {
    case Bank::Temporary:
        return temporary[reg].data();
    case Bank::Primary:
        return primary[reg].data();
    case Bank::Output:
        return output[reg].data();
    case Bank::Internal:
        for (unsigned n = 0; n < lanes_; n++)
            scratch[n] = std::bit_cast<std::uint32_t>(internal_[o.reg][offset & 3][n]);
        return scratch.data();
    default:
        break;
    }
    std::fill_n(scratch.data(), lanes_, o.bank == Bank::Secondary ? (*secondary_)[reg] : same_word(o, offset));
    return scratch.data();
}

std::uint32_t* UsseMachine::target(const UsseOperand& o, unsigned offset) {
    const unsigned reg = o.reg + offset;
    switch (o.bank) {
    case Bank::Primary:
        return primary[reg].data();
    case Bank::Output:
        return output[reg].data();
    case Bank::Secondary:
        return &(*secondary_)[reg];  // only a program that runs once writes there
    case Bank::Internal:  // whole numbers lie there as in any registers
        return reinterpret_cast<std::uint32_t*>(internal_[o.reg][offset & 3].data());
    default:
        return temporary[reg].data();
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
        const std::uint32_t *const low = words(o, 0, scratch[0]), *const high = words(o, 1, scratch[1]);
        for (unsigned n = 0; n < lanes_; n++)
            out[n] = static_cast<float>(ten_of(low[n], high[n], from));
    } else {
        alignas(32) Register scratch;
        const unsigned width = width_of(format);
        const auto [word, shift] = place_of(format, from);
        const std::uint32_t* const in = words(o, word, scratch);
        if (format == UsseFormat::F32)
            std::memcpy(out, in, lanes_ * sizeof(float));
        else if (format == UsseFormat::F16)
            from_halves(in, from & 1, out, lanes_);
        else if (is_signed(format))
            for (unsigned n = 0; n < lanes_; n++)
                out[n] = static_cast<float>(static_cast<std::int32_t>(in[n] << (32 - width - shift)) >> (32 - width));
        else
            for (unsigned n = 0; n < lanes_; n++)
                out[n] = static_cast<float>(static_cast<std::int32_t>(in[n] >> shift & ((1u << width) - 1)));
    }
    // The sign's bit alone: std::fabs of a Debug build changes what is not a number.
    if (o.absolute)
        for (unsigned n = 0; n < lanes_; n++)
            out[n] = std::bit_cast<float>(std::bit_cast<std::uint32_t>(out[n]) & 0x7FFF'FFFF);
    if (o.negate)
        for (unsigned n = 0; n < lanes_; n++)
            out[n] = std::bit_cast<float>(std::bit_cast<std::uint32_t>(out[n]) ^ 0x8000'0000);
}

// Every write of a register comes here: only the lanes that take part change, and only these bits.
void UsseMachine::put(std::uint32_t* to, const std::uint32_t* from, std::uint32_t bits) const {
    if (all_ && bits == ~0u)
        std::memcpy(to, from, lanes_ * sizeof *to);
    else if (all_)
        for (unsigned n = 0; n < lanes_; n++)
            to[n] = (to[n] & ~bits) | (from[n] & bits);
    else
        for (unsigned n = 0; n < lanes_; n++)
            to[n] = (to[n] & ~(bits & active_[n])) | (from[n] & bits & active_[n]);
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
        if (format == UsseFormat::F16 && op.moves_halves())
            for (unsigned n = 0; n < lanes_; n++)
                raw[n] = from[n] == from[n] ? to_shader_half(from[n]) : to_half(from[n]);
        else if (format == UsseFormat::F16)
            to_shader_halves(from, raw.data(), lanes_);
        else
            for (unsigned n = 0; n < lanes_; n++)
                raw[n] = static_cast<std::uint32_t>(static_cast<std::int32_t>(from[n])) & all;
        if (shift)
            for (unsigned n = 0; n < lanes_; n++)
                raw[n] <<= shift;
        put(target(o, word), raw.data(), all << shift);
    }
}

void UsseMachine::pack(const UsseInstruction& op) {
    const float up = whole(op.from) && op.normalize ? 1.0f / largest(op.from) : 1.0f;
    const float down = whole(op.to) && (op.normalize || (op.to == UsseFormat::C10 && op.from != op.to)) ? largest(op.to) : 1.0f;
    const bool fixed = op.to == UsseFormat::C10;
    const float most = fixed ? static_cast<float>(kMostOfTen) : largest(op.to), scale = up * down;
    const float least = !is_signed(op.to) ? 0.0f : fixed || op.normalize ? -most : -most - 1;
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
        if (scale != 1.0f)
            for (unsigned n = 0; n < lanes_; n++)
                v[n] *= scale;
        unsigned done = 0;
#if VITAEMU_F16C
        for (; whole(op.to) && done + 4 <= lanes_; done += 4) {  // the same steps as below
            const __m128 value = _mm_loadu_ps(v + done), held = _mm_min_ps(_mm_max_ps(value, _mm_set1_ps(least)), _mm_set1_ps(most));
            _mm_storeu_ps(v + done, _mm_cvtepi32_ps(_mm_cvtps_epi32(_mm_and_ps(held, _mm_cmpord_ps(value, value)))));
        }
#endif
        if (whole(op.to))
            for (unsigned n = done; n < lanes_; n++) {
                const float held = v[n] > least ? (v[n] < most ? v[n] : most) : least;
                v[n] = v[n] == v[n] ? static_cast<float>(static_cast<std::int32_t>(nearest(held))) : 0.0f;
            }
    }
    store(op, result_);
}

void UsseMachine::bits(const UsseInstruction& op) {
    alignas(32) Register a, b, out;
    const std::uint32_t turned = op.source[1].negate ? ~0u : 0;
    const bool halves = op.from == UsseFormat::U16;
    for (unsigned r = 0; r < op.repeat; r++) {
        const std::uint32_t* const x = words(op.source[0], r, a);
        const std::uint32_t* const y = words(op.source[1], op.source[1].bank == Bank::Immediate ? 0 : r, b);
        for (unsigned n = 0; n < lanes_; n++) {
            const std::uint32_t v = x[n], w = y[n] ^ turned;
            switch (op.operation) {
            case Operation::And:
                out[n] = v & w;
                break;
            case Operation::Or:
                out[n] = v | w;
                break;
            case Operation::Xor:
                out[n] = v ^ w;
                break;
            default:
                out[n] = !halves ? shifted(op.operation, v, w)
                                 : shifted_short(op.operation, v & 0xFFFF, w & 0xFFFF) | shifted_short(op.operation, v >> 16, w >> 16) << 16;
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
            const std::int32_t v = o.ten ? ten_of(low[n], high[n], c) : static_cast<std::int32_t>(low[n] >> (8 * c) & 255);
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
    alignas(32) Fours in[3], out;
    for (unsigned k = 0; k < 3; k++)
        load_four(op.source[k], in[k]);
    const std::int32_t most = op.target.ten ? kMostOfTen : 255, least = op.target.ten ? -kMostOfTen : 0;
    for (unsigned c = 0; c < 4; c++) {
        const auto& factors = c == 3 ? op.alpha : op.colour;
        const unsigned how = c == 3 ? op.alpha_meets : op.colour_meets;
        for (unsigned n = 0; n < lanes_; n++) {
            const auto factor = [&](const UsseInstruction::Factor& f) {
                std::int32_t v = 0;
                switch (f.of) {
                case Of::Zero:
                    break;
                case Of::FirstColour:
                    v = in[0][c][n];
                    break;
                case Of::SecondColour:
                    v = in[1][c][n];
                    break;
                case Of::ThirdColour:
                    v = in[2][c][n];
                    break;
                case Of::FirstAlpha:
                    v = in[0][3][n];
                    break;
                case Of::SecondAlpha:
                    v = in[1][3][n];
                    break;
                case Of::ThirdAlpha:
                    v = in[2][3][n];
                    break;
                case Of::Saturated:
                    v = std::min(in[0][3][n], 255 - in[1][3][n]);
                    break;
                }
                return f.inverted ? 255 - v : v;
            };
            const std::int32_t a = in[0][c][n], b = in[1][c][n];
            const std::int32_t v = how == 2   ? std::min(a, b)
                                   : how == 3 ? std::max(a, b)
                                              : over_255(a * factor(factors[0]) + (how ? -b : b) * factor(factors[1]));
            out[c][n] = std::clamp(v, least, most);
        }
    }
    store_four(op.target, op.mask, out);
}

// Of bytes, whole numbers that go round at 256 or are held there. Of 10-bit fixed point as a blend.
void UsseMachine::mad_four(const UsseInstruction& op) {
    alignas(32) Fours a, b, c, out;
    load_four(op.source[0], a);
    load_four(op.source[1], b);
    load_four(op.source[2], c);
    const bool ten = op.target.ten;
    for (unsigned channel = 0; channel < 4; channel++) {
        const bool alpha = channel == 3;
        const auto& x = a[op.source[0].swizzle[channel]];
        const auto& y = b[op.source[1].swizzle[channel]];
        const auto& z = (alpha ? op.adds_first_alpha : op.adds_colour & 1) ? a[op.adds_colour == 3 ? 3 : channel] : c[op.adds_colour == 2 ? 3 : channel];
        for (unsigned n = 0; n < lanes_; n++) {
            const std::int32_t product = ten ? over_255(x[n] * y[n]) : x[n] * y[n], v = op.source[2].negate ? product - z[n] : product + z[n];
            out[channel][n] = ten ? std::clamp(v, -kMostOfTen, kMostOfTen) : op.held ? std::clamp(v, 0, 255) : v;
        }
    }
    store_four(op.target, op.mask, out);
}

// Whole numbers as they are, or 10-bit fixed point
void UsseMachine::move_whole(const UsseInstruction& op) {
    if (op.from == UsseFormat::S32) {
        alignas(32) Register scratch;
        return put(target(op.target, 0), words(op.source[0], 0, scratch));
    }
    for (unsigned c = 0; c < 4; c++)
        if (op.mask >> c & 1)
            load(op.source[0], op.from, c, result_[c].data());
    store(op, result_);
}

void UsseMachine::blend(const UsseInstruction& op) {
    using Of = UsseInstruction::Factor::Of;
    if (!op.blends_bytes())
        return blend_any(op);
    const auto meet = [](std::int32_t a, std::int32_t fa, std::int32_t b, std::int32_t fb, unsigned how) -> std::int32_t {
        const auto times = [](std::int32_t v, std::int32_t f) { return v * f; };
        switch (how) {
        case 0:
            return std::min((times(a, fa) + times(b, fb) + 127) / 255, 255);
        case 1:
            return std::max((times(a, fa) - times(b, fb) + 127) / 255, 0);
        case 2:
            return std::min(a, b);
        default:
            return std::max(a, b);
        }
    };
    for (unsigned r = 0; r < op.repeat; r++) {
        alignas(32) Register a, b, blended;
        const std::uint32_t* const x = words(op.source[0], r, a);
        const std::uint32_t* const y = words(op.source[1], r, b);
        std::uint32_t* const to = target(op.target, r);
        std::uint32_t bits = 0;
        for (unsigned c = 0; c < 4; c++)
            bits |= op.mask >> c & 1 ? 255u << (8 * c) : 0;
        unsigned done = 0;
#if VITAEMU_F16C
        const __m128i low = _mm_set1_epi32(255), rounding = _mm_set1_epi32(127);
        for (; done + 4 <= lanes_; done += 4) {  // four at once, by the same rules as below
            const __m128i first = _mm_loadu_si128(reinterpret_cast<const __m128i*>(x + done)), second = _mm_loadu_si128(reinterpret_cast<const __m128i*>(y + done));
            __m128i out = _mm_setzero_si128();
            for (unsigned c = 0; c < 4; c++) {
                if (!(op.mask >> c & 1))
                    continue;
                const __m128i shift = _mm_cvtsi32_si128(static_cast<int>(8 * c));
                const __m128i a_ = _mm_and_si128(_mm_srl_epi32(first, shift), low), b_ = _mm_and_si128(_mm_srl_epi32(second, shift), low);
                const auto& factors = c == 3 ? op.alpha : op.colour;
                const unsigned how = c == 3 ? op.alpha_meets : op.colour_meets;
                __m128i v;
                if (how > 1) {
                    v = how == 2 ? _mm_min_epi16(a_, b_) : _mm_max_epi16(a_, b_);
                } else {
                    const auto factor = [&](const UsseInstruction::Factor& f) {
                        const __m128i of = f.of == Of::FirstColour    ? a_
                                           : f.of == Of::SecondColour ? b_
                                           : f.of == Of::FirstAlpha   ? _mm_srli_epi32(first, 24)
                                           : f.of == Of::SecondAlpha  ? _mm_srli_epi32(second, 24)
                                                                      : _mm_setzero_si128();
                        return f.inverted ? _mm_xor_si128(of, low) : of;
                    };
                    const __m128i fa = factor(factors[0]), fb = how ? _mm_sub_epi16(_mm_setzero_si128(), factor(factors[1])) : factor(factors[1]);
                    // The sum of both products; a half more, so that the division is right for all there can be
                    const __m128i sum = _mm_madd_epi16(_mm_or_si128(a_, _mm_slli_epi32(b_, 16)), _mm_or_si128(_mm_and_si128(fa, _mm_set1_epi32(0xFFFF)), _mm_slli_epi32(fb, 16)));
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
            const std::uint32_t first = x[n], second = y[n];
            const auto factor = [&](const UsseInstruction::Factor& f, unsigned c) {
                const std::uint32_t v = f.of == Of::FirstColour    ? first >> (8 * c) & 255
                                        : f.of == Of::SecondColour ? second >> (8 * c) & 255
                                        : f.of == Of::FirstAlpha   ? first >> 24
                                        : f.of == Of::SecondAlpha  ? second >> 24
                                                                   : 0;
                return static_cast<std::int32_t>(f.inverted ? 255 - v : v);
            };
            std::uint32_t out = 0;
            for (unsigned c = 0; c < 4; c++) {
                if (!(op.mask >> c & 1))
                    continue;
                const auto& factors = c == 3 ? op.alpha : op.colour;
                const std::int32_t v = meet(static_cast<std::int32_t>(first >> (8 * c) & 255), factor(factors[0], c),
                                            static_cast<std::int32_t>(second >> (8 * c) & 255), factor(factors[1], c), c == 3 ? op.alpha_meets : op.colour_meets);
                out |= static_cast<std::uint32_t>(v) << (8 * c);
            }
            blended[n] = out;
        }
        put(to, blended.data(), bits);
    }
}

// One level for every square of 2 x 2 pixels, from its first line and column
void levels_of(const Texture& texture, const float* u, const float* v, float* levels, unsigned lanes) {
    for (unsigned n = 0; n < lanes; n++) {
        const unsigned first = n & ~(1u | kBelow), right = first | 1, below = first | kBelow;
        levels[n] = n == first ? texture.level_between({u[first], u[right], u[below]}, {v[first], v[right], v[below]}) : levels[first];
    }
}

void cube_levels_of(const Texture& texture, const float* x, const float* y, const float* z, float* levels, unsigned lanes) {
    for (unsigned n = 0; n < lanes; n++) {
        const unsigned first = n & ~(1u | kBelow), right = first | 1, below = first | kBelow;
        levels[n] = n == first ? texture.cube_level_between({x[first], y[first], z[first]}, {x[right], y[right], z[right]}, {x[below], y[below], z[below]}) : levels[first];
    }
}

void UsseMachine::texture(const UsseInstruction& op, const Texture& from) {
    using Detail = UsseInstruction::Detail;
    if (op.dimension == 1 && from.height != 1)
        throw GpuUnknown("a texture of one coordinate that has more than one line");
    alignas(32) Values at[3]{};
    for (unsigned c = 0; c < op.dimension; c++)
        load(op.source[0], op.from, c, at[c].data());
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
            if (op.dimension == 3)
                down.reg = static_cast<std::uint8_t>(down.reg + (down.bank == Bank::Internal ? 1 : op.from == UsseFormat::F16 ? 2 : 4));
            for (unsigned c = 0; c < 4; c++) {
                load(op.source[2], op.from, c, slope[0][c].data());
                if (op.dimension == 3)
                    load(down, op.from, c, slope[1][c].data());
            }
            for (unsigned n = 0; n < lanes_; n++) {
                if (op.dimension == 3) {
                    const float d[3] = {at[0][n], at[1][n], at[2][n]}, across[3] = {slope[0][0][n], slope[0][1][n], slope[0][2][n]},
                                under[3] = {slope[1][0][n], slope[1][1][n], slope[1][2][n]};
                    levels[n] = from.cube_level(d, across, under);
                } else if (op.dimension == 2) {
                    levels[n] = from.level(slope[0][0][n], slope[0][1][n], slope[0][2][n], slope[0][3][n]);
                } else {
                    levels[n] = from.level(slope[0][0][n], 0.0f, slope[0][1][n], 0.0f);
                }
            }
        } else {
            if (neighbours_) {
                if (op.dimension == 3)
                    cube_levels_of(from, at[0].data(), at[1].data(), at[2].data(), levels.data(), lanes_);
                else
                    levels_of(from, at[0].data(), at[1].data(), levels.data(), lanes_);
            }
            if (op.detail == Detail::Bias) {
                alignas(32) Values bias;
                load(op.source[2], op.from, 0, bias.data());
                for (unsigned n = 0; n < lanes_; n++)
                    levels[n] += bias[n];
            }
        }
    }
    const auto as = op.to == UsseFormat::U8 ? Texture::As::Stored : op.to == UsseFormat::F16 ? Texture::As::Half : Texture::As::Float;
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
    case Alu::Difference:
        return wide(x) - wide(y);
    case Alu::Sum:
        result = x + y;
        break;
    case Alu::Product:
        result = x * y;
        break;
    case Alu::And:
        result = x & y;
        break;
    case Alu::Or:
        result = x | y;
        break;
    case Alu::Xor:
        result = x ^ y;
        break;
    case Alu::ShiftLeft:
        result = shifted(Operation::ShiftLeft, x, y);
        break;
    case Alu::ShiftRight:
        result = shifted(Operation::ShiftRight, x, y);
        break;
    case Alu::ShiftRightSigned:
        result = shifted(Operation::ShiftRightSigned, x, y);
        break;
    case Alu::RotateLeft:
        result = shifted(Operation::RotateLeft, x, y);
        break;
    default:
        result = x;
        break;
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
        alignas(32) Values a, b;
        load(op.source[0], op.from, channel, a.data());
        if (op.alu != Alu::First) {
            load(op.source[1], op.from, channel, b.data());
            for (unsigned n = 0; n < lanes_; n++)
                a[n] = op.alu == Alu::Sum ? a[n] + b[n] : op.alu == Alu::Product ? a[n] * b[n] : a[n] - b[n];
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
    const unsigned width = width_of(op.from), per_word = 32 / width;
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
        std::uint32_t x = in[0][n] >> shift[0] & all, y = in[1][n] >> shift[1] & all;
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
    alignas(32) std::array<Register, 4> met;
    for (unsigned c = 0; c < op.channels; c++)
        judge(op, c, met[c]);
    // Of floats two registers are written, or an internal one with its four channels.
    const bool floats = op.channels == 4, internal = op.target.bank == Bank::Internal;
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
    if (op.marks == UsseInstruction::Marks::One)
        for (Register& channel : met)
            for (unsigned n = 0; n < lanes_; n++)
                channel[n] &= halves ? 0x3C00'3C00 : floats ? 0x3F80'0000 : 1;
    const unsigned written = floats && !halves && !internal ? 2 : op.channels;
    for (unsigned c = 0; c < written; c++)
        put(target(op.target, halves ? c / 2 : c), met[c].data(), halves ? 0xFFFFu << (c % 2 * 16) : ~0u);
}

void UsseMachine::select(const UsseInstruction& op) {
    // Elements of 8 or 16 bits; a 32-bit number is chosen byte by byte, all of them by one test.
    const unsigned width = op.from == UsseFormat::S16 ? 16 : 8, count = 32 / width;
    const bool words32 = op.from == UsseFormat::S32;
    alignas(32) Register scratch[3], out;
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
            if (op.by_byte)
                tested = test_in[n] >> (words32 ? 0 : 8 * e) & 0xFF;
            else if (words32)
                tested = static_cast<std::int32_t>(test_in[n]);
            else if (width == 16)
                tested = static_cast<std::int16_t>(test_in[n] >> (e * 16));
            else
                tested = test_in[n] >> (e * 8) & 0xFF;
            result |= (holds(op, tested) ? x[n] : y[n]) & element;
        }
        out[n] = result;
    }
    put(target(op.target, 0), out.data(), bits);
}

// Each half by itself; no more than 16 bits of a result are kept.
void UsseMachine::mad_short(const UsseInstruction& op) {
    alignas(32) Register a, b, c, out;
    const std::uint32_t* const x = words(op.source[0], 0, a);
    const std::uint32_t* const y = words(op.source[1], 0, b);
    const std::uint32_t* const z = words(op.source[2], 0, c);
    const std::uint32_t of_y = op.offset & 0xFFFF, of_z = op.offset >> 16;
    for (unsigned n = 0; n < lanes_; n++) {
        const auto half = [&](unsigned shift) {
            const std::uint32_t more = z[n] >> shift & of_z;
            return ((x[n] >> shift & 0xFFFF) * (y[n] >> shift & of_y) + (op.source[2].negate ? 0u - more : more)) & 0xFFFF;
        };
        out[n] = half(0) | half(16) << 16;
    }
    put(target(op.target, 0), out.data());
}

void UsseMachine::mad_whole(const UsseInstruction& op) {
    alignas(32) Register scratch[3], out;
    const std::uint32_t* const x = words(op.source[0], 0, scratch[0]);
    const std::uint32_t* const y = words(op.source[1], 0, scratch[1]);
    const std::uint32_t* const z = words(op.source[2], 0, scratch[2]);
    if (op.operation == Operation::Mad32) {
        for (unsigned n = 0; n < lanes_; n++) {
            const std::uint32_t b = op.source[1].negate ? 0u - y[n] : y[n], c = op.source[2].negate ? 0u - z[n] : z[n];
            out[n] = (op.high ? (x[n] >> 16) * b << 16 : (x[n] & 0xFFFF) * b) + c;
        }
    } else {
        const unsigned first = op.high ? 16 : 0, second = op.second_high ? 16 : 0;
        for (unsigned n = 0; n < lanes_; n++) {
            std::uint32_t a = x[n] >> first & 0xFFFF, b = y[n] >> second & 0xFFFF;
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
        const std::uint32_t at = offset[n] & 0xFFFF, part = offset[n] >> 16;
        if (at + 4 > part || at % 4 || base[n] % 4)
            throw GpuUnknown("an address in local memory: " + std::to_string(base[n]) + " and " + std::to_string(at) + " of " + std::to_string(part));
        const std::uint64_t key = std::uint64_t{base[n] + at} << 8 | n;
        if (store) {
            local_[key] = value[n];
            continue;
        }
        const auto held = local_.find(key);
        if (held == local_.end())
            throw GpuUnknown("local memory that is read before it is written");
        out[n] = held->second;
    }
    if (!store)
        put(target(op.target, 0), out.data());
}

void UsseMachine::load_memory(const UsseInstruction& op) {
    if (op.local)
        return local_memory(op);
    if (!memory_)
        throw GpuUnknown("a pixel program that reads memory");
    alignas(32) Register scratch[3];
    std::array<Register, 16> out{};
    const std::uint32_t* const from = words(op.source[0], 0, scratch[0]);
    const std::uint32_t* const first = words(op.source[1], 0, scratch[1]);
    const std::uint32_t* const second = words(op.source[2], 0, scratch[2]);
    for (unsigned n = 0; n < lanes_; n++) {
        if (!all_ && !active_[n])
            continue;
        std::uint32_t loaded[16];
        memory_->read(from[n] + first[n] + second[n] + op.offset, loaded, op.channels * 4u);
        for (unsigned w = 0; w < op.channels; w++)
            out[w][n] = loaded[w];
    }
    for (unsigned w = 0; w < op.channels; w++)
        put(target(op.target, w), out[w].data());
}

namespace {
float settled(float v) { return v == v ? v : std::bit_cast<float>(kNotANumber); }
// 0 with its sign for what is smaller than a normal number.
float flushed(float v) { return std::bit_cast<std::uint32_t>(v) & 0x7F80'0000 ? v : std::copysign(0.0f, v); }
// 0 is above -0. If one is not a number it is the other, and b if both are none.
float smaller_of(float a, float b) {
    a = flushed(a), b = flushed(b);
    return a != a ? b : b != b ? a : a == b ? (std::signbit(a) ? a : b) : a < b ? a : b;
}
float larger_of(float a, float b) {
    a = flushed(a), b = flushed(b);
    return a != a ? b : b != b ? a : a == b ? (std::signbit(a) ? b : a) : a > b ? a : b;
}
}  // namespace

// What works on floats: gives its results, and does not store them yet.
void UsseMachine::compute(const UsseInstruction& op) {
    const unsigned lanes = lanes_;
    const bool chip = op.from == UsseFormat::F32;  // 16-bit floats are worked out in full, and rounded
    alignas(32) Values a, b, c;
    if (op.operation == Operation::Dot && chip) {
        std::array<Values, 4> x, y;
        for (unsigned channel = 0; channel < op.channels; channel++) {
            load(op.source[0], op.from, channel, x[channel].data());
            load(op.source[1], op.from, channel, y[channel].data());
        }
        for (unsigned n = 0; n < lanes; n++) {
            const float p[4] = {x[0][n], x[1][n], x[2][n], x[3][n]}, q[4] = {y[0][n], y[1][n], y[2][n], y[3][n]};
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
            const unsigned across = 1, down = neighbours_ ? kBelow : 2, step = op.operation == Operation::SlopeX ? across : down;
            for (unsigned n = 0; n < lanes; n++) {
                const unsigned first = n & ~(across | down);
                out[n] = first + step >= lanes_ ? 0.0f : chip ? chip::sum(a[first + step], -a[first]) : settled(a[first + step] - a[first]);
            }
            break;
        }
        case Operation::Reciprocal:
            for (unsigned n = 0; n < lanes; n++)
                out[n] = chip ? chip::reciprocal(a[n]) : settled(1.0f / a[n]);
            break;
        case Operation::ReciprocalRoot:
            for (unsigned n = 0; n < lanes; n++)
                out[n] = chip ? chip::reciprocal_root(a[n]) : settled(1.0f / std::sqrt(flushed(a[n])));  // the library's, where it is not an instruction, sees what is smaller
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
        default:
            std::copy_n(a.data(), lanes, out);
            break;
        }
    }
    if (op.single)
        for (unsigned channel = 1; channel < 4; channel++)
            result_[channel] = result_[0];
}

void UsseMachine::step(const UsseProgram& program, std::size_t number, const std::vector<const Texture*>& textures) {
    const UsseInstruction& op = program.instructions[number];
    const UsseEights* const eights = program.eights.empty() || !program.eights[number].kernel ? nullptr : &program.eights[number];
    if (eights) {  // up to seven lanes more than there are, which nobody looks at
        eights->kernel(reinterpret_cast<std::byte*>(this), *eights, all_ || eights->apart ? nullptr : active_.data(), (lanes_ + 7) & ~7u);
        if (!eights->apart)
            return;
    }
    switch (op.operation) {
    case Operation::Pack:
        return pack(op);
    case Operation::Blend:
        return blend(op);
    case Operation::Texture:
        return texture(op, *textures[op.texture]);
    case Operation::And:
    case Operation::Or:
    case Operation::Xor:
    case Operation::ShiftLeft:
    case Operation::RotateLeft:
    case Operation::ShiftRight:
    case Operation::ShiftRightSigned:
        return bits(op);
    case Operation::Test:
        return test(op);
    case Operation::CompareMask:
        return compare_mask(op);
    case Operation::Select:
        return select(op);
    case Operation::MadShort:
        return mad_short(op);
    case Operation::MadFour:
        return mad_four(op);
    case Operation::Move:
        if (whole(op.from))
            return move_whole(op);
        break;
    case Operation::Load:
        return load_memory(op);
    case Operation::Store:
        return local_memory(op);
    case Operation::Depth: {
        alignas(32) Register scratch;
        put(depth_.data(), words(op.source[0], 0, scratch));
        marked_ = true;
        for (unsigned n = 0; n < lanes_; n++)
            if (all_ || active_[n])
                deep_[n] = ~0u;
        return;
    }
    case Operation::Mad32:
    case Operation::Mad16:
        return mad_whole(op);
    default:
        break;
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
        bool all = true, any = false;
        for (unsigned n = 0; n < lanes_; n++) {
            const bool here = at[n] == now, takes_part = here && (op.when < 0 || (predicate_[static_cast<unsigned>(op.when)][n] != 0) != op.unless);
            active_[n] = takes_part ? ~0u : 0;
            all &= takes_part;
            any |= takes_part;
            if (here)
                at[n] = takes_part && op.operation == Operation::Branch ? op.offset : now + 1;
        }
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

void UsseMachine::run(const UsseProgram& program, Uniforms& secondary, const std::vector<const Texture*>& textures, unsigned lanes, GpuView* memory,
                      bool neighbours) {
    const FlushDenormals flush;
    secondary_ = &secondary;
    memory_ = memory;
    lanes_ = lanes;
    all_ = true;
    neighbours_ = neighbours && lanes % kPiece == 0;
    pending_ = nullptr;
    if (!local_.empty())
        local_.clear();
    const unsigned wide = (lanes + 7) & ~7u;  // what is looked at of a register
    if (std::exchange(marked_, false)) {
        killed_.fill(0);
        deep_.fill(0);
    }
    for (unsigned n = 0; n < std::min(program.temporaries, kRegisters); n++)
        std::fill_n(temporary[n].begin(), wide, 0u);
    if (program.internals)
        for (auto& reg : internal_)
            for (Values& channel : reg)
                std::fill_n(channel.begin(), wide, 0.0f);
    for (std::size_t n = 0; n < program.sames.size(); n++)
        same_[n].fill(program.sames[n].is_register ? secondary[program.sames[n].value] : program.sames[n].value);
    if (program.splits) {
        for (Register& p : predicate_)
            p.fill(0);
        run_apart(program, textures);
        all_ = true;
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
