// The commonest instructions for eight lanes at a time, from the registers to the registers,
// with the operands looked up when the program is read. They give what UsseMachine::compute,
// pack, bits, blend and store give, bit for bit; what is not taken here is left to those.
#include <algorithm>
#include <bit>
#include <cstddef>

#include "hw/gpu/chip_floats.h"
#include "hw/gpu/lanes.h"
#include "hw/gpu/usse.h"

namespace vitaemu {

#if VITAEMU_EIGHTS
namespace {
using Operation = UsseInstruction::Operation;
using Bank = UsseOperand::Bank;
using From = UsseEights::From;
using To = UsseEights::To;

VITAEMU_AVX2 VITAEMU_ALWAYS __m256i all(std::uint32_t v) { return _mm256_set1_epi32(static_cast<int>(v)); }

VITAEMU_AVX2 VITAEMU_ALWAYS __m256i words_of(const std::byte* machine, const From& from, std::size_t lane) {
    return _mm256_loadu_si256(reinterpret_cast<const __m256i*>(machine + from.at + lane * from.step));
}

VITAEMU_AVX2 VITAEMU_ALWAYS __m256 fetch(const std::byte* machine, const From& from, std::size_t lane) {
    __m256i words = words_of(machine, from, lane);
    __m256 value;
    if (from.half) {
        const __m256i low = _mm256_setr_epi8(0, 1, 4, 5, 8, 9, 12, 13, -1, -1, -1, -1, -1, -1, -1, -1, 0, 1, 4, 5, 8, 9, 12, 13, -1, -1, -1, -1, -1, -1, -1, -1);
        const __m256i high = _mm256_setr_epi8(2, 3, 6, 7, 10, 11, 14, 15, -1, -1, -1, -1, -1, -1, -1, -1, 2, 3, 6, 7, 10, 11, 14, 15, -1, -1, -1, -1, -1, -1, -1, -1);
        words = _mm256_permute4x64_epi64(_mm256_shuffle_epi8(words, from.half == 1 ? low : high), 0x08);
        value = _mm256_cvtph_ps(_mm256_castsi256_si128(words));
    } else {
        value = _mm256_castsi256_ps(words);
    }
    return _mm256_xor_ps(_mm256_and_ps(value, _mm256_castsi256_ps(all(from.keep))), _mm256_castsi256_ps(all(from.flip)));
}

VITAEMU_AVX2 VITAEMU_ALWAYS void put(std::uint32_t* to, __m256i words, const std::uint32_t* active, std::size_t lane) {
    auto* const at = reinterpret_cast<__m256i*>(to + lane);
    if (active)
        words = _mm256_blendv_epi8(_mm256_loadu_si256(at), words, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(active + lane)));
    _mm256_storeu_si256(at, words);
}

// What the chip makes of 32-bit floats; 16-bit ones are worked out in full (work), and rounded.
template <Operation kOf>
VITAEMU_AVX2 VITAEMU_ALWAYS __m256 chip_work(__m256 a, __m256 b, __m256 c) {
    if constexpr (kOf == Operation::Mad)
        return chip::eights::sum(chip::eights::product(a, b), c);
    else if constexpr (kOf == Operation::Mul)
        return chip::eights::product(a, b);
    else if constexpr (kOf == Operation::Add)
        return chip::eights::sum(a, b);
    else if constexpr (kOf == Operation::Fraction)
        return chip::eights::sum(a, _mm256_xor_ps(_mm256_floor_ps(b), _mm256_set1_ps(-0.0f)));
    else if constexpr (kOf == Operation::Reciprocal)
        return chip::eights::reciprocal(a);
    else if constexpr (kOf == Operation::ReciprocalRoot)
        return chip::eights::reciprocal_root(a);
    else if constexpr (kOf == Operation::Log2)
        return chip::eights::log2(a);
    else
        return chip::eights::exp2(a);
}

template <Operation kOf>
VITAEMU_AVX2 VITAEMU_ALWAYS __m256 work(__m256 a, __m256 b, __m256 c) {
    __m256 out;
    if constexpr (kOf == Operation::Mad)
        out = _mm256_add_ps(_mm256_mul_ps(a, b), c);
    else if constexpr (kOf == Operation::Mul)
        out = _mm256_mul_ps(a, b);
    else if constexpr (kOf == Operation::Add)
        out = _mm256_add_ps(a, b);
    else if constexpr (kOf == Operation::Fraction)
        out = _mm256_sub_ps(a, _mm256_floor_ps(b));
    else if constexpr (kOf == Operation::Min || kOf == Operation::Max) {
        // Both ways round, as 0 is above -0. If one is not a number it is the other, and b if both are none.
        constexpr bool kLess = kOf == Operation::Min;
        const __m256 ab = kLess ? _mm256_min_ps(a, b) : _mm256_max_ps(a, b), ba = kLess ? _mm256_min_ps(b, a) : _mm256_max_ps(b, a);  // each gives its second then
        const __m256 one = _mm256_blendv_ps(ba, ab, _mm256_cmp_ps(a, a, _CMP_UNORD_Q));
        return _mm256_blendv_ps(kLess ? _mm256_or_ps(ab, ba) : _mm256_and_ps(ab, ba), one, _mm256_cmp_ps(a, b, _CMP_UNORD_Q));
    }
    else if constexpr (kOf == Operation::Reciprocal)
        out = _mm256_div_ps(_mm256_set1_ps(1.0f), a);
    else if constexpr (kOf == Operation::ReciprocalRoot)
        out = _mm256_div_ps(_mm256_set1_ps(1.0f), _mm256_sqrt_ps(a));
    else if constexpr (kOf == Operation::Log2)
        out = lanes::log2_eights(a);
    else if constexpr (kOf == Operation::Exp2)
        out = lanes::exp2_eights(a);
    else
        return a;
    // What is not a number is always the same one, whatever order the operands were in
    return _mm256_blendv_ps(out, _mm256_castsi256_ps(all(kNotANumber)), _mm256_cmp_ps(out, out, _CMP_UNORD_Q));
}

constexpr unsigned sources_of(Operation operation) {
    switch (operation) {
    case Operation::Mad:
        return 3;
    case Operation::Mul:
    case Operation::Add:
    case Operation::Fraction:
    case Operation::Min:
    case Operation::Max:
    case Operation::Dot:
        return 2;
    default:
        return 1;
    }
}

// The kernel for Choose is that of a move of 16-bit floats (UsseInstruction::moves_halves).
template <Operation kOf>
VITAEMU_AVX2 VITAEMU_ALWAYS __m256i halves(__m256 value) { return _mm256_cvtepu16_epi32(lanes::shader_halves<kOf == Operation::Choose>(value)); }

template <Operation kOf, bool kChip>
VITAEMU_AVX2 void arithmetic(std::byte* machine, const UsseEights& op, const std::uint32_t* active, unsigned lanes) {
    const From* const from = op.from.data();
    for (std::size_t lane = 0; lane < lanes; lane += 8) {
        __m256 result[4];
        if constexpr (kOf == Operation::Dot && kChip) {
            __m256 a[4], b[4];
            for (unsigned c = 0; c < op.computed; c++)
                a[c] = fetch(machine, from[3 * c], lane), b[c] = fetch(machine, from[3 * c + 1], lane);
            result[0] = chip::eights::sum_of_products(a, b, op.computed);
        } else if constexpr (kOf == Operation::Dot) {
            __m256 sum = _mm256_setzero_ps();
            for (unsigned c = 0; c < op.computed; c++)
                sum = _mm256_add_ps(sum, _mm256_mul_ps(fetch(machine, from[3 * c], lane), fetch(machine, from[3 * c + 1], lane)));
            result[0] = work<Operation::Add>(sum, _mm256_set1_ps(-0.0f), sum);
        } else {
            for (unsigned c = 0; c < op.computed; c++) {
                const __m256 a = fetch(machine, from[3 * c], lane);
                const __m256 b = sources_of(kOf) > 1 ? fetch(machine, from[3 * c + 1], lane) : a, d = sources_of(kOf) > 2 ? fetch(machine, from[3 * c + 2], lane) : a;
                if constexpr (kChip)
                    result[c] = chip_work<kOf>(a, b, d);
                else
                    result[c] = work<kOf>(a, b, d);
            }
        }
        for (unsigned n = 0; n < op.stored; n++) {
            const To& to = op.to[n];
            auto* const at = reinterpret_cast<std::uint32_t*>(machine + to.at);
            const __m256 value = result[to.channel];
            const auto there = [&]() VITAEMU_AVX2 { return _mm256_loadu_si256(reinterpret_cast<const __m256i*>(at + lane)); };
            switch (to.half) {
            case 0:
                put(at, _mm256_castps_si256(value), active, lane);
                break;
            case 1:
                put(at, _mm256_blend_epi16(there(), halves<kOf>(value), 0x55), active, lane);
                break;
            case 2:
                put(at, _mm256_blend_epi16(there(), _mm256_slli_epi32(halves<kOf>(value), 16), 0xAA), active, lane);
                break;
            default:
                put(at, _mm256_or_si256(halves<kOf>(value), _mm256_slli_epi32(halves<kOf>(result[to.channel + 1]), 16)), active, lane);
                break;
            }
        }
    }
    _mm256_zeroupper();
}

// Two 16-bit floats that lie in one register, for eight lanes: from.half says which of them is
// which, and keep and flip are for both.
struct Two {
    __m256 first, second;  // lanes 0 to 3, lanes 4 to 7
};
VITAEMU_AVX2 VITAEMU_ALWAYS Two fetch_two(const std::byte* machine, const From& from, std::size_t lane) {
    __m256i words = words_of(machine, from, lane);
    if (from.half == UsseEights::kLowTwice)
        words = _mm256_blend_epi16(words, _mm256_slli_epi32(words, 16), 0xAA);
    else if (from.half == UsseEights::kHighTwice)
        words = _mm256_blend_epi16(words, _mm256_srli_epi32(words, 16), 0x55);
    else if (from.half == UsseEights::kTurned)
        words = _mm256_or_si256(_mm256_srli_epi32(words, 16), _mm256_slli_epi32(words, 16));
    words = _mm256_xor_si256(_mm256_and_si256(words, all(from.keep)), all(from.flip));
    return {_mm256_cvtph_ps(_mm256_castsi256_si128(words)), _mm256_cvtph_ps(_mm256_extracti128_si256(words, 1))};
}

template <Operation kOf>
VITAEMU_AVX2 void arithmetic_twos(std::byte* machine, const UsseEights& op, const std::uint32_t* active, unsigned lanes) {
    const From* const from = op.from.data();
    for (std::size_t lane = 0; lane < lanes; lane += 8) {
        __m256i result[2];
        for (unsigned p = 0; p < op.computed; p++) {
            const Two a = fetch_two(machine, from[3 * p], lane);
            const Two b = sources_of(kOf) > 1 ? fetch_two(machine, from[3 * p + 1], lane) : a, c = sources_of(kOf) > 2 ? fetch_two(machine, from[3 * p + 2], lane) : a;
            constexpr bool kMoves = kOf == Operation::Choose;
            result[p] = _mm256_inserti128_si256(_mm256_castsi128_si256(lanes::shader_halves<kMoves>(work<kOf>(a.first, b.first, c.first))),
                                                lanes::shader_halves<kMoves>(work<kOf>(a.second, b.second, c.second)), 1);
        }
        for (unsigned p = 0; p < op.stored; p++) {
            auto* const at = reinterpret_cast<std::uint32_t*>(machine + op.to[p].at);
            __m256i words = result[p];
            if (op.to[p].half != 3) {
                const __m256i there = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(at + lane));
                words = op.to[p].half == 1 ? _mm256_blend_epi16(there, words, 0x55) : _mm256_blend_epi16(there, words, 0xAA);
            }
            put(at, words, active, lane);
        }
    }
    _mm256_zeroupper();
}

// The nearest, the even one of two; 0 for what is not a number
VITAEMU_AVX2 VITAEMU_ALWAYS __m256i byte_of(__m256 value, __m256 scale) {
    return _mm256_cvtps_epi32(_mm256_min_ps(_mm256_max_ps(_mm256_mul_ps(value, scale), _mm256_setzero_ps()), _mm256_set1_ps(255.0f)));
}

VITAEMU_AVX2 VITAEMU_ALWAYS void put_bytes(std::uint32_t* at, __m256i out, const UsseEights& op, const std::uint32_t* active, std::size_t lane) {
    if (op.bits != ~0u)
        out = _mm256_blendv_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(at + lane)), out, all(op.bits));
    put(at, out, active, lane);
}

// Floats to bytes, of which there is one for each channel that is computed.
VITAEMU_AVX2 void bytes(std::byte* machine, const UsseEights& op, const std::uint32_t* active, unsigned lanes) {
    const __m256 scale = _mm256_set1_ps(op.scale);
    auto* const at = reinterpret_cast<std::uint32_t*>(machine + op.to[0].at);
    for (std::size_t lane = 0; lane < lanes; lane += 8) {
        __m256i out = _mm256_setzero_si256();
        for (unsigned c = 0; c < op.computed; c++)
            out = _mm256_or_si256(out, _mm256_sll_epi32(byte_of(fetch(machine, op.from[3 * c], lane), scale), _mm_cvtsi32_si128(op.to[c].half)));
        put_bytes(at, out, op, active, lane);
    }
    _mm256_zeroupper();
}

// The same from 16-bit floats in two registers, two in each.
VITAEMU_AVX2 void bytes_twos(std::byte* machine, const UsseEights& op, const std::uint32_t* active, unsigned lanes) {
    const __m256 scale = _mm256_set1_ps(op.scale);
    const __m256i order = _mm256_setr_epi8(0, 1, 4, 5, 2, 3, 6, 7, 8, 9, 12, 13, 10, 11, 14, 15, 0, 1, 4, 5, 2, 3, 6, 7, 8, 9, 12, 13, 10, 11, 14, 15);
    auto* const at = reinterpret_cast<std::uint32_t*>(machine + op.to[0].at);
    for (std::size_t lane = 0; lane < lanes; lane += 8) {
        const Two a = fetch_two(machine, op.from[0], lane), b = fetch_two(machine, op.from[3], lane);
        const __m256i first = _mm256_packus_epi32(byte_of(a.first, scale), byte_of(b.first, scale));
        const __m256i second = _mm256_packus_epi32(byte_of(a.second, scale), byte_of(b.second, scale));
        // Now lanes 0, 1, 4, 5 and 2, 3, 6, 7
        const __m256i out = _mm256_permute4x64_epi64(_mm256_shuffle_epi8(_mm256_packus_epi16(first, second), order), 0xD8);
        put_bytes(at, out, op, active, lane);
    }
    _mm256_zeroupper();
}

template <Operation kOf>
VITAEMU_AVX2 void bitwise(std::byte* machine, const UsseEights& op, const std::uint32_t* active, unsigned lanes) {
    for (std::size_t lane = 0; lane < lanes; lane += 8)
        for (unsigned r = 0; r < op.stored; r++) {
            const __m256i a = words_of(machine, op.from[3 * r], lane);
            const __m256i b = _mm256_xor_si256(words_of(machine, op.from[3 * r + 1], lane), all(op.from[3 * r + 1].flip)), by = _mm256_and_si256(b, all(31));
            __m256i out;  // a shift by 32 or more leaves nothing, or the sign: just as these instructions have it
            if constexpr (kOf == Operation::And)
                out = _mm256_and_si256(a, b);
            else if constexpr (kOf == Operation::Or)
                out = _mm256_or_si256(a, b);
            else if constexpr (kOf == Operation::Xor)
                out = _mm256_xor_si256(a, b);
            else if constexpr (kOf == Operation::ShiftLeft)
                out = _mm256_sllv_epi32(a, b);
            else if constexpr (kOf == Operation::RotateLeft)
                out = _mm256_or_si256(_mm256_sllv_epi32(a, by), _mm256_srlv_epi32(a, _mm256_sub_epi32(all(32), by)));
            else if constexpr (kOf == Operation::ShiftRight)
                out = _mm256_srlv_epi32(a, b);
            else
                out = _mm256_srav_epi32(a, b);
            put(reinterpret_cast<std::uint32_t*>(machine + op.to[r].at), out, active, lane);
        }
    _mm256_zeroupper();
}

using Factor = UsseInstruction::Factor;
// A factor of all four bytes of eight lanes; the alphas are there already, in each byte of a lane.
VITAEMU_AVX2 VITAEMU_ALWAYS __m256i factor(const Factor& f, __m256i a, __m256i b, __m256i first_alpha, __m256i second_alpha) {
    const __m256i of = f.of == Factor::Of::FirstColour    ? a
                       : f.of == Factor::Of::SecondColour ? b
                       : f.of == Factor::Of::FirstAlpha   ? first_alpha
                       : f.of == Factor::Of::SecondAlpha  ? second_alpha
                                                          : _mm256_setzero_si256();
    return f.inverted ? _mm256_xor_si256(of, _mm256_set1_epi8(-1)) : of;
}

VITAEMU_AVX2 void blend_bytes(std::byte* machine, const UsseEights& op, const std::uint32_t* active, unsigned lanes) {
    const __m256i alpha = all(0xFF00'0000), zero = _mm256_setzero_si256(), rounding = all(127), one = all(1);
    const __m256i spread = _mm256_setr_epi8(3, 3, 3, 3, 7, 7, 7, 7, 11, 11, 11, 11, 15, 15, 15, 15, 3, 3, 3, 3, 7, 7, 7, 7, 11, 11, 11, 11, 15, 15, 15, 15);
    const bool sums = op.meets[0] < 2 || op.meets[1] < 2, picks = op.meets[0] > 1 || op.meets[1] > 1;
    // All ones for the 16-bit factors that are taken away
    const __m256i less = _mm256_blend_epi16(_mm256_set1_epi16(op.meets[0] == 1 ? -1 : 0), _mm256_set1_epi16(op.meets[1] == 1 ? -1 : 0), 0x88);
    const __m256i picked = _mm256_blendv_epi8(all(op.meets[0] > 1 ? ~0u : 0), all(op.meets[1] > 1 ? ~0u : 0), alpha);
    const auto pick = [](unsigned how, __m256i a, __m256i b) VITAEMU_AVX2 { return how == 2 ? _mm256_min_epu8(a, b) : _mm256_max_epu8(a, b); };
    auto* const at = reinterpret_cast<std::uint32_t*>(machine + op.to[0].at);
    for (std::size_t lane = 0; lane < lanes; lane += 8) {
        const __m256i a = words_of(machine, op.from[0], lane), b = words_of(machine, op.from[1], lane);
        __m256i out = zero;
        if (sums) {
            const __m256i alpha_a = _mm256_shuffle_epi8(a, spread), alpha_b = _mm256_shuffle_epi8(b, spread);
            const __m256i fa = _mm256_blendv_epi8(factor(op.factors[0][0], a, b, alpha_a, alpha_b), factor(op.factors[1][0], a, b, alpha_a, alpha_b), alpha);
            const __m256i fb = _mm256_blendv_epi8(factor(op.factors[0][1], a, b, alpha_a, alpha_b), factor(op.factors[1][1], a, b, alpha_a, alpha_b), alpha);
            const auto half = [&](__m256i a16, __m256i b16, __m256i fa16, __m256i fb16) VITAEMU_AVX2 {
                fb16 = _mm256_sub_epi16(_mm256_xor_si256(fb16, less), less);
                // n / 255 is (n + 1 + n / 256) / 256 up to where it is above 255 in any case
                const auto divide = [&](__m256i n) VITAEMU_AVX2 {
                    n = _mm256_max_epi32(_mm256_add_epi32(n, rounding), zero);
                    return _mm256_srli_epi32(_mm256_add_epi32(_mm256_add_epi32(n, one), _mm256_srli_epi32(n, 8)), 8);
                };
                return _mm256_packs_epi32(divide(_mm256_madd_epi16(_mm256_unpacklo_epi16(a16, b16), _mm256_unpacklo_epi16(fa16, fb16))),
                                          divide(_mm256_madd_epi16(_mm256_unpackhi_epi16(a16, b16), _mm256_unpackhi_epi16(fa16, fb16))));
            };
            out = _mm256_packus_epi16(half(_mm256_unpacklo_epi8(a, zero), _mm256_unpacklo_epi8(b, zero), _mm256_unpacklo_epi8(fa, zero), _mm256_unpacklo_epi8(fb, zero)),
                                      half(_mm256_unpackhi_epi8(a, zero), _mm256_unpackhi_epi8(b, zero), _mm256_unpackhi_epi8(fa, zero), _mm256_unpackhi_epi8(fb, zero)));
        }
        if (picks)
            out = _mm256_blendv_epi8(out, _mm256_blendv_epi8(pick(op.meets[0], a, b), pick(op.meets[1], a, b), alpha), picked);
        put_bytes(at, out, op, active, lane);
    }
    _mm256_zeroupper();
}

// The kernels for floats: channel by channel, with 32-bit ones the chip's way, and two channels of
// 16-bit floats at once.
struct Kernels {
    UsseEights::Kernel each = nullptr, twos = nullptr;
};
template <Operation kOf, bool kTwos = false>
constexpr Kernels kernels(bool chip) {
    if constexpr (kTwos)
        return {chip ? arithmetic<kOf, true> : arithmetic<kOf, false>, arithmetic_twos<kOf>};
    else
        return {chip ? arithmetic<kOf, true> : arithmetic<kOf, false>, nullptr};
}
Kernels kernels_of(Operation operation, bool chip) {
    switch (operation) {
    case Operation::Mul:
        return kernels<Operation::Mul, true>(chip);
    case Operation::Add:
        return kernels<Operation::Add, true>(chip);
    case Operation::Fraction:
        return kernels<Operation::Fraction, true>(chip);
    case Operation::Mad:
        return kernels<Operation::Mad, true>(chip);
    case Operation::Min:  // these have nothing to round
        return kernels<Operation::Min, true>(false);
    case Operation::Max:
        return kernels<Operation::Max, true>(false);
    case Operation::Move:
        return kernels<Operation::Move, true>(false);
    case Operation::Choose:
        return kernels<Operation::Choose, true>(false);
    case Operation::Dot:
        return kernels<Operation::Dot>(chip);
    case Operation::Reciprocal:
        return kernels<Operation::Reciprocal>(chip);
    case Operation::ReciprocalRoot:
        return kernels<Operation::ReciprocalRoot>(chip);
    case Operation::Log2:
        return kernels<Operation::Log2>(chip);
    case Operation::Exp2:
        return kernels<Operation::Exp2>(chip);
    default:
        return {};
    }
}
UsseEights::Kernel bitwise_of(Operation operation) {
    switch (operation) {
    case Operation::And:
        return bitwise<Operation::And>;
    case Operation::Or:
        return bitwise<Operation::Or>;
    case Operation::Xor:
        return bitwise<Operation::Xor>;
    case Operation::ShiftLeft:
        return bitwise<Operation::ShiftLeft>;
    case Operation::RotateLeft:
        return bitwise<Operation::RotateLeft>;
    case Operation::ShiftRight:
        return bitwise<Operation::ShiftRight>;
    case Operation::ShiftRightSigned:
        return bitwise<Operation::ShiftRightSigned>;
    default:
        return nullptr;
    }
}
bool is_float(UsseFormat format) { return format == UsseFormat::F32 || format == UsseFormat::F16; }
constexpr float kFixed[4] = {0.0f, 1.0f, 2.0f, 0.5f};  // the last four parts of a swizzle
}  // namespace

// Places are counted in bytes from the machine's start.
bool UsseMachine::look_up(UsseProgram& program, std::size_t number, UsseEights& out) {
    static const UsseMachine measure{};
    const auto place = [&](const auto& member) {
        return static_cast<std::uint32_t>(reinterpret_cast<const std::byte*>(&member) - reinterpret_cast<const std::byte*>(&measure));
    };
    const UsseInstruction& op = program.instructions[number];
    // Where a word of a register is, if every lane has its own.
    const auto own = [&](const UsseOperand& o, unsigned word) -> std::uint32_t {
        switch (o.bank) {
        case Bank::Temporary:
            return place(measure.temporary[o.reg + word]);
        case Bank::Primary:
            return place(measure.primary[o.reg + word]);
        case Bank::Output:
            return place(measure.output[o.reg + word]);
        case Bank::Internal:
            return place(measure.internal_[o.reg][word & 3]);
        default:
            return ~0u;
        }
    };
    const auto same = [&](UsseProgram::Same what, From& f) {
        std::size_t at = 0;
        while (at < program.sames.size() && program.sames[at] != what)
            at++;
        if (at == kSames)
            return false;
        if (at == program.sames.size())
            program.sames.push_back(what);
        f.at = place(measure.same_[at]);
        f.step = 0;
        return true;
    };
    const auto word_of = [&](const UsseOperand& o, unsigned word, From& f) {
        f.at = own(o, word);
        f.step = 4;
        if (f.at != ~0u)
            return true;
        return same(o.bank == Bank::Secondary ? UsseProgram::Same{true, o.reg + word} : UsseProgram::Same{false, same_word(o, word)}, f);
    };
    const auto channel_of = [&](const UsseOperand& o, UsseFormat format, unsigned part, From& f) {
        f = {0, 4, 0, o.absolute ? 0x7FFF'FFFFu : ~0u, o.negate ? 0x8000'0000u : 0};
        if (part >= 4)
            return same({false, std::bit_cast<std::uint32_t>(kFixed[part - 4])}, f);
        if (o.bank == Bank::Internal || format == UsseFormat::F32)
            return word_of(o, part, f);
        f.half = static_cast<std::uint8_t>(1 + part % 2);
        return word_of(o, part / 2, f);
    };
    // Two channels of 16-bit floats, if one register has them both.
    const auto two_of = [&](const UsseOperand& o, unsigned first, unsigned second, From& f) {
        f = {0, 4, UsseEights::kAsTheyAre, o.absolute ? 0x7FFF'7FFFu : ~0u, o.negate ? 0x8000'8000u : 0};
        if (first >= 4 && second >= 4)
            return same({false, to_half(kFixed[first - 4]) | to_half(kFixed[second - 4]) << 16}, f);
        if (first >= 4 || second >= 4 || first / 2 != second / 2 || o.bank == Bank::Internal)
            return false;
        f.half = first % 2 ? (second % 2 ? UsseEights::kHighTwice : UsseEights::kTurned) : second % 2 ? UsseEights::kAsTheyAre : UsseEights::kLowTwice;
        return word_of(o, first / 2, f);
    };

    if (op.operation == Operation::Blend) {
        if (!op.blends_bytes() || op.repeat != 1 || op.target.bank == Bank::Secondary || op.target.bank == Bank::Internal || !word_of(op.source[0], 0, out.from[0]) ||
            !word_of(op.source[1], 0, out.from[1]))
            return false;
        out.kernel = blend_bytes;
        out.of_bytes = true;
        out.computed = out.stored = 1;
        out.sources = 2;
        out.to[0] = {own(op.target, 0), 0, 0};
        out.factors = {op.colour, op.alpha};
        out.meets = {op.colour_meets, op.alpha_meets};
        for (unsigned c = 0; c < 4; c++)
            out.bits |= op.mask >> c & 1 ? 255u << (8 * c) : 0;
        return true;
    }
    if (const UsseEights::Kernel kernel = bitwise_of(op.operation)) {
        if (op.target.bank == Bank::Secondary || op.repeat > out.to.size() || op.from == UsseFormat::U16)
            return false;
        for (unsigned r = 0; r < op.repeat; r++) {
            if (!word_of(op.source[0], r, out.from[3 * r]) || !word_of(op.source[1], op.source[1].bank == Bank::Immediate ? 0 : r, out.from[3 * r + 1]))
                return false;
            out.from[3 * r + 1].flip = op.source[1].negate ? ~0u : 0;
            out.to[out.stored++] = {own(op.target, r), 0, 0};
        }
        out.computed = out.stored;
        out.sources = 2;
        out.kernel = kernel;
        return true;
    }
    if (!is_float(op.from) || op.target.bank == Bank::Secondary)
        return false;
    const bool packs = op.operation == Operation::Pack, dot = op.operation == Operation::Dot, one = dot || (op.single && !packs);
    if (op.operation == Operation::Choose)
        return false;
    const Operation operation = packs ? Operation::Move : op.moves_halves() ? Operation::Choose : op.operation;
    const Kernels kernels = kernels_of(operation, op.from == UsseFormat::F32);
    const unsigned sources = sources_of(operation);
    const bool to_bytes = packs && op.to == UsseFormat::U8 && op.target.bank != Bank::Internal;
    if (!kernels.each || (!to_bytes && !is_float(op.to)))
        return false;
    // Both of a pair are put apart until both have read.
    const bool first = !packs && op.with_next, second = !packs && number && program.instructions[number - 1].with_next;
    out.sources = static_cast<std::uint8_t>(sources);
    if (to_bytes) {
        out.of_bytes = true;
        out.scale = op.normalize ? 255.0f : 1.0f;
        for (unsigned c = 0; c < 4; c++)
            out.bits |= op.mask >> c & 1 ? 255u << (8 * c) : 0;
        out.to[0].at = own(op.target, 0);
    }

    const auto twos = [&] {
        if (op.from != UsseFormat::F16 || one || first || second || (!to_bytes && (op.to != UsseFormat::F16 || !kernels.twos || op.target.bank == Bank::Internal)))
            return false;
        for (unsigned p = 0; p < 2; p++) {
            const unsigned written = op.mask >> (2 * p) & 3;
            if (!written && !to_bytes)
                continue;
            for (unsigned n = 0; n < sources; n++) {
                unsigned a = op.source[n].swizzle[2 * p], b = op.source[n].swizzle[2 * p + 1];
                if (written != 3)  // only one of them counts
                    a = b = !written ? 4 : written == 1 ? a : b;
                if (!two_of(op.source[n], a, b, out.from[3 * out.computed + n]))
                    return false;
            }
            out.computed++;
            if (!to_bytes)
                out.to[out.stored++] = {own(op.target, p), static_cast<std::uint8_t>(written), 0};
        }
        out.kernel = to_bytes ? bytes_twos : kernels.twos;
        if (to_bytes)
            out.stored = 1;
        return true;
    };
    if (twos())
        return true;
    out.computed = out.stored = 0;
    out.kernel = to_bytes ? bytes : kernels.each;

    std::uint8_t result_of[4] = {};
    for (unsigned c = 0; c < 4; c++) {
        if (dot ? c >= op.channels : one ? c != 0 : !(op.mask >> c & 1))
            continue;
        for (unsigned n = 0; n < sources; n++) {
            const bool two = packs && op.two_sources();
            const unsigned part = op.source[n].swizzle[c];
            if (two && part > 3)
                return false;
            if (!channel_of(op.source[two ? part >> 1 : n], op.from, two ? part & 1 : part, out.from[3 * out.computed + n]))
                return false;
        }
        if (to_bytes)
            out.to[out.computed].half = static_cast<std::uint8_t>(8 * c);
        result_of[c] = out.computed++;
    }
    if (to_bytes) {
        out.stored = 1;
        return true;
    }
    out.apart = first || second;
    for (unsigned c = 0; c < 4; c++) {
        if (!(op.mask >> c & 1))
            continue;
        const std::uint8_t result = one ? std::uint8_t{0} : result_of[c];
        To& to = out.to[out.stored++];
        if (out.apart)
            to = {place((first ? measure.held_ : measure.result_)[c]), 0, result};
        else if (op.target.bank == Bank::Internal || op.to == UsseFormat::F32)
            to = {own(op.target, c), 0, result};
        else if (c % 2 == 0 && !one && (op.mask >> c & 2))
            to = {own(op.target, c++ / 2), 3, result};
        else
            to = {own(op.target, c / 2), static_cast<std::uint8_t>(1 + c % 2), result};
    }
    return true;
}

namespace {
// Whether all of a register is written, whatever it was before
bool all_of(const UsseEights& op, const To& to) { return op.of_bytes ? op.bits == ~0u : to.half == 0 || to.half == 3; }

template <typename Work>
void each_source(auto& op, Work&& work) {
    for (unsigned k = 0; k < op.computed; k++)
        for (unsigned n = 0; n < op.sources; n++)
            work(op.from[3 * k + n]);
}
}  // namespace

void UsseMachine::settle(UsseProgram& program, const Uniforms& uniforms) {
    if (!program.direct)
        return;
    const FlushDenormals flush;
    auto* const start = reinterpret_cast<std::byte*>(this);
    const auto place = [&](unsigned same) { return static_cast<std::uint32_t>(reinterpret_cast<std::byte*>(&same_[same]) - start); };
    std::vector<UsseProgram::Same> sames = program.sames;
    for (std::size_t n = 0; n < sames.size(); n++) {
        if (sames[n].is_register)
            sames[n] = {false, uniforms[sames[n].value]};
        same_[n].fill(sames[n].value);
    }
    // Registers that have one value for all lanes by now, and which of `sames` that is
    struct Known {
        std::uint32_t at;
        unsigned same;
    };
    std::vector<Known> known;
    const auto find = [&](std::uint32_t at) { return std::find_if(known.begin(), known.end(), [&](const Known& k) { return k.at == at; }); };
    std::vector<UsseEights> steps;
    const auto put_back = [&](std::vector<Known>::iterator it) {  // into its register, for all lanes
        UsseEights step{};
        step.kernel = bitwise<Operation::Or>;
        step.computed = step.stored = 1;
        step.sources = 2;
        step.from[0] = step.from[1] = {place(it->same), 0};
        step.to[0] = {it->at};
        steps.push_back(step);
    };
    for (UsseEights step : program.steps) {
        bool same = true;
        each_source(step, [&](From& f) {
            if (const auto it = f.step ? find(f.at) : known.end(); it != known.end()) {
                f.at = place(it->same);
                f.step = 0;
            }
            same &= f.step == 0;
        });
        for (unsigned k = 0; k < step.stored; k++)
            same &= all_of(step, step.to[k]) || find(step.to[k].at) != known.end();
        if (same) {
            step.kernel(start, step, nullptr, 8);
            for (unsigned k = 0; k < step.stored; k++) {
                const UsseProgram::Same value{false, *reinterpret_cast<const std::uint32_t*>(start + step.to[k].at)};
                const auto at = static_cast<std::size_t>(std::find(sames.begin(), sames.end(), value) - sames.begin());
                if (at == kSames)
                    return;  // no room: the program stays as it is
                if (at == sames.size()) {
                    sames.push_back(value);
                    same_[at].fill(value.value);
                }
                if (const auto it = find(step.to[k].at); it != known.end())
                    it->same = static_cast<unsigned>(at);
                else
                    known.push_back({step.to[k].at, static_cast<unsigned>(at)});
            }
            continue;
        }
        for (unsigned k = 0; k < step.stored; k++)
            if (const auto it = find(step.to[k].at); it != known.end()) {
                if (!all_of(step, step.to[k]))
                    put_back(it);
                known.erase(it);
            }
        steps.push_back(step);
    }
    program.results = {};
    program.sames = std::move(sames);
    program.steps = std::move(steps);
    for (unsigned o = 0; o < 2; o++)
        if (const auto it = find(static_cast<std::uint32_t>(reinterpret_cast<std::byte*>(&output[o]) - start)); it != known.end())
            program.results[o].same = true, program.results[o].value = program.sames[it->same].value;
    find_results(program, true);
}
#else
bool UsseMachine::look_up(UsseProgram&, std::size_t, UsseEights&) { return false; }
void UsseMachine::settle(UsseProgram&, const Uniforms&) {}
#endif

// Where the first two output registers are when the steps are done, and whether they depend on
// what they were before. leaves_out: a last step that only copies may go.
void UsseMachine::find_results(UsseProgram& program, [[maybe_unused]] bool leaves_out) {
    static const UsseMachine measure{};
    const auto place = [&](const auto& member) {
        return static_cast<std::uint32_t>(reinterpret_cast<const std::byte*>(&member) - reinterpret_cast<const std::byte*>(&measure));
    };
    for (unsigned o = 0; o < 2; o++) {
        UsseProgram::Result& result = program.results[o];
        const std::uint32_t own = place(measure.output[o]);
        result.at = own;
#if VITAEMU_EIGHTS
        if (!program.direct)
            continue;
        std::vector<UsseEights>& steps = program.steps;
        std::size_t last = steps.size();  // that writes it
        bool touched = false;
        for (std::size_t n = 0; n < steps.size(); n++) {
            bool reads = false, writes = false, whole = false;
            each_source(steps[n], [&](const From& f) { reads |= f.step && f.at == own; });
            for (unsigned k = 0; k < steps[n].stored; k++)
                if (steps[n].to[k].at == own)
                    writes = true, whole = all_of(steps[n], steps[n].to[k]);
            if (!touched && (reads || writes)) {
                touched = true;
                result.needs_there = reads || !whole;
            }
            if (writes)
                last = n;
        }
        if (!touched)
            result.needs_there = false;
        if (result.same)
            continue;
        if (last == steps.size()) {
            result.untouched = true;
            continue;
        }
        // If that is only a copy of another register, which stays as it is, that one will do.
        const UsseEights& copy = steps[last];
        const From &a = copy.from[0], &b = copy.from[1];
        bool stays = leaves_out && copy.stored == 1 && a.step && a.at != own;
        if (copy.kernel == bitwise<Operation::Or>)
            stays &= !b.step && !b.flip && program.sames[(b.at - place(measure.same_)) / sizeof measure.same_[0]] == UsseProgram::Same{false, 0};
        else
            stays &= (copy.kernel == arithmetic<Operation::Move, false> || copy.kernel == arithmetic<Operation::Choose, false>) && copy.to[0].half == 0 && !a.half && a.keep == ~0u && !a.flip;
        for (std::size_t n = last + 1; stays && n < steps.size(); n++) {
            each_source(steps[n], [&](const From& f) { stays &= !(f.step && f.at == own); });
            for (unsigned k = 0; k < steps[n].stored; k++)
                stays &= steps[n].to[k].at != a.at;
        }
        if (stays) {
            result.at = a.at;
            steps.erase(steps.begin() + static_cast<std::ptrdiff_t>(last));
        }
#endif
    }
}

void UsseMachine::prepare(UsseProgram& program) {
    program.internals = false;
    bool changes = false;  // what is the same for all lanes: then it is not looked up before
    for (const UsseInstruction& op : program.instructions) {
        program.internals |= op.target.bank == UsseOperand::Bank::Internal;
        for (const UsseOperand& o : op.source)
            program.internals |= o.bank == UsseOperand::Bank::Internal;
        changes |= op.target.bank == UsseOperand::Bank::Secondary;
    }
    program.eights.clear();
    program.steps.clear();
    program.sames.clear();
    program.results = {};
    program.direct = false;
    if (eights() && !changes) {
        program.eights.resize(program.instructions.size());
        program.direct = !program.splits;
        for (std::size_t n = 0; n < program.instructions.size(); n++) {
            if (!look_up(program, n, program.eights[n]))
                program.eights[n] = {};
            program.direct &= program.eights[n].kernel && !program.eights[n].apart;
        }
        if (program.direct)
            program.steps = program.eights;
    }
    find_results(program, false);
}

}  // namespace vitaemu
