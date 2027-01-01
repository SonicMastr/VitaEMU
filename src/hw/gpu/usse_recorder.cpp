// Notes down what the kernels do (usse_eights.cpp) instead of doing it: the same files are included,
// but what they call an instruction of the processor is here a function that adds one to an EightCode.
#include "hw/gpu/usse_recorder.h"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <iterator>
#include <utility>

#include "hw/gpu/chip_floats.h"
#include "hw/gpu/lanes.h"

namespace vitaemu {

#if VITAEMU_EIGHTS
// Some compilers have macros for some of these, and simde for all.
#undef _mm256_abs_epi32
#undef _mm256_add_epi32
#undef _mm256_add_epi8
#undef _mm256_add_ps
#undef _mm256_and_ps
#undef _mm256_and_si256
#undef _mm256_andnot_ps
#undef _mm256_andnot_si256
#undef _mm256_blend_epi16
#undef _mm256_blend_epi32
#undef _mm256_blendv_epi8
#undef _mm256_blendv_ps
#undef _mm256_broadcastsi128_si256
#undef _mm256_castps_si256
#undef _mm256_castsi128_si256
#undef _mm256_castsi256_ps
#undef _mm256_castsi256_si128
#undef _mm256_cmp_ps
#undef _mm256_cmpeq_epi32
#undef _mm256_cmpgt_epi32
#undef _mm256_cvtepi32_ps
#undef _mm256_cvtepu16_epi32
#undef _mm256_cvtph_ps
#undef _mm256_cvtps_epi32
#undef _mm256_cvtps_ph
#undef _mm256_cvttps_epi32
#undef _mm256_div_ps
#undef _mm256_extracti128_si256
#undef _mm256_floor_ps
#undef _mm256_i32gather_epi32
#undef _mm256_inserti128_si256
#undef _mm256_madd_epi16
#undef _mm256_maddubs_epi16
#undef _mm256_max_epi32
#undef _mm256_max_epu8
#undef _mm256_max_ps
#undef _mm256_min_epi32
#undef _mm256_min_epu8
#undef _mm256_min_ps
#undef _mm256_mul_epu32
#undef _mm256_mul_ps
#undef _mm256_mullo_epi32
#undef _mm256_or_ps
#undef _mm256_or_si256
#undef _mm256_packs_epi32
#undef _mm256_packus_epi16
#undef _mm256_packus_epi32
#undef _mm256_permute4x64_epi64
#undef _mm256_set1_epi16
#undef _mm256_set1_epi32
#undef _mm256_set1_epi8
#undef _mm256_set1_ps
#undef _mm256_set_m128i
#undef _mm256_setr_epi8
#undef _mm256_setzero_ps
#undef _mm256_setzero_si256
#undef _mm256_shuffle_epi8
#undef _mm256_sll_epi32
#undef _mm256_slli_epi32
#undef _mm256_slli_epi64
#undef _mm256_sllv_epi32
#undef _mm256_sqrt_ps
#undef _mm256_srai_epi32
#undef _mm256_srav_epi32
#undef _mm256_srli_epi32
#undef _mm256_srli_epi64
#undef _mm256_srlv_epi32
#undef _mm256_sub_epi16
#undef _mm256_sub_epi32
#undef _mm256_sub_ps
#undef _mm256_unpackhi_epi16
#undef _mm256_unpackhi_epi8
#undef _mm256_unpacklo_epi16
#undef _mm256_unpacklo_epi8
#undef _mm256_xor_ps
#undef _mm256_xor_si256
#undef _mm_add_epi16
#undef _mm_add_epi8
#undef _mm_and_si128
#undef _mm_cmpeq_epi16
#undef _mm_cvtsi32_si128
#undef _mm_or_si128
#undef _mm_packs_epi32
#undef _mm_set1_epi16
#undef _mm_setr_epi8
#undef _mm_setzero_si128
#undef _mm_srli_epi16
#undef _mm_sub_epi8
#undef VITAEMU_AVX2
#define VITAEMU_AVX2
#undef VITAEMU_ALWAYS
#define VITAEMU_ALWAYS inline

namespace recorded {
namespace {
using Op = EightOp;
using Value = EightCode::Value;
// NOLINTBEGIN(bugprone-reserved-identifier): the compiler's names, so that the kernels compile against both
struct __m256i {
    Value v = EightCode::kNone;
};
struct __m256 {
    Value v = EightCode::kNone;
};
struct __m128i {
    Value v = EightCode::kNone;
};
// NOLINTEND(bugprone-reserved-identifier)

thread_local EightCode* code = nullptr;  // where it is noted
Value make(Op op, Value a, Value b = EightCode::kNone, Value c = EightCode::kNone, std::uint32_t number = 0) {
    return code->make(op, a, b, c, number);
}

// The operations of one kind each: of two values, of one, and of one with a number in the instruction.
template <Op op, class To>
To two(To a, To b) {
    return {make(op, a.v, b.v)};
}
template <Op op, class To, class From>
To one(From a) {
    return {make(op, a.v)};
}
template <Op op, class To, class From>
To with_number(From a, int number) {
    return {make(op, a.v, EightCode::kNone, EightCode::kNone, static_cast<std::uint32_t>(number))};
}

// Those that may be unused are not needed for ARM64.
constexpr auto _mm256_add_epi32 = two<Op::Add32, __m256i>;
constexpr auto _mm256_sub_epi32 = two<Op::Sub32, __m256i>;
constexpr auto _mm256_and_si256 = two<Op::And, __m256i>;
constexpr auto _mm256_or_si256 = two<Op::Or, __m256i>;
constexpr auto _mm256_xor_si256 = two<Op::Xor, __m256i>;
constexpr auto _mm256_andnot_si256 = two<Op::AndNot, __m256i>;
constexpr auto _mm256_and_ps = two<Op::And, __m256>;
constexpr auto _mm256_or_ps = two<Op::Or, __m256>;
constexpr auto _mm256_xor_ps = two<Op::Xor, __m256>;
constexpr auto _mm256_andnot_ps = two<Op::AndNot, __m256>;
constexpr auto _mm256_cmpeq_epi32 = two<Op::Equal32, __m256i>;
constexpr auto _mm256_cmpgt_epi32 = two<Op::Greater32, __m256i>;
constexpr auto _mm256_min_epi32 = two<Op::Min32, __m256i>;
constexpr auto _mm256_max_epi32 = two<Op::Max32, __m256i>;
constexpr auto _mm256_mullo_epi32 = two<Op::Multiply32, __m256i>;
[[maybe_unused]] constexpr auto _mm256_mul_epu32 = two<Op::MultiplyWide, __m256i>;
[[maybe_unused]] constexpr auto _mm256_add_epi8 = two<Op::Add8, __m256i>;
constexpr auto _mm256_sub_epi16 = two<Op::Sub16, __m256i>;
constexpr auto _mm256_madd_epi16 = two<Op::MultiplyAdd16, __m256i>;
[[maybe_unused]] constexpr auto _mm256_maddubs_epi16 = two<Op::MultiplyAddBytes, __m256i>;
constexpr auto _mm256_min_epu8 = two<Op::MinBytes, __m256i>;
constexpr auto _mm256_max_epu8 = two<Op::MaxBytes, __m256i>;
constexpr auto _mm256_shuffle_epi8 = two<Op::Shuffle8, __m256i>;
constexpr auto _mm256_srlv_epi32 = two<Op::RightEach, __m256i>;
constexpr auto _mm256_sllv_epi32 = two<Op::LeftEach, __m256i>;
constexpr auto _mm256_srav_epi32 = two<Op::RightSignedEach, __m256i>;
constexpr auto _mm256_packus_epi32 = two<Op::Pack32, __m256i>;
constexpr auto _mm256_packs_epi32 = two<Op::Pack32Signed, __m256i>;
constexpr auto _mm256_packus_epi16 = two<Op::Pack16, __m256i>;
constexpr auto _mm256_unpacklo_epi8 = two<Op::LowBytes, __m256i>;
constexpr auto _mm256_unpackhi_epi8 = two<Op::HighBytes, __m256i>;
constexpr auto _mm256_unpacklo_epi16 = two<Op::LowHalves, __m256i>;
constexpr auto _mm256_unpackhi_epi16 = two<Op::HighHalves, __m256i>;
constexpr auto _mm256_add_ps = two<Op::AddFloats, __m256>;
constexpr auto _mm256_sub_ps = two<Op::SubFloats, __m256>;
constexpr auto _mm256_mul_ps = two<Op::MultiplyFloats, __m256>;
constexpr auto _mm256_div_ps = two<Op::DivideFloats, __m256>;
constexpr auto _mm256_min_ps = two<Op::MinFloats, __m256>;
constexpr auto _mm256_max_ps = two<Op::MaxFloats, __m256>;
// Of 128 bits, which are the lower ones of a value
constexpr auto _mm_and_si128 = two<Op::And, __m128i>;
constexpr auto _mm_or_si128 = two<Op::Or, __m128i>;
constexpr auto _mm_add_epi16 = two<Op::Add16, __m128i>;
constexpr auto _mm_cmpeq_epi16 = two<Op::Equal16, __m128i>;
constexpr auto _mm_packs_epi32 = two<Op::Pack32Signed, __m128i>;

constexpr auto _mm256_abs_epi32 = one<Op::Abs32, __m256i, __m256i>;
constexpr auto _mm256_cvtepi32_ps = one<Op::ToFloats, __m256, __m256i>;
constexpr auto _mm256_cvtps_epi32 = one<Op::ToWhole, __m256i, __m256>;
constexpr auto _mm256_cvttps_epi32 = one<Op::CutToWhole, __m256i, __m256>;
constexpr auto _mm256_sqrt_ps = one<Op::Root, __m256, __m256>;
constexpr auto _mm256_cvtph_ps = one<Op::FromHalves, __m256, __m128i>;
constexpr auto _mm256_cvtepu16_epi32 = one<Op::Widen16, __m256i, __m128i>;

constexpr auto _mm256_srli_epi32 = with_number<Op::Right32, __m256i, __m256i>;
constexpr auto _mm256_slli_epi32 = with_number<Op::Left32, __m256i, __m256i>;
constexpr auto _mm256_srai_epi32 = with_number<Op::RightSigned32, __m256i, __m256i>;
[[maybe_unused]] constexpr auto _mm256_srli_epi64 = with_number<Op::Right64, __m256i, __m256i>;
[[maybe_unused]] constexpr auto _mm256_slli_epi64 = with_number<Op::Left64, __m256i, __m256i>;
constexpr auto _mm_srli_epi16 = with_number<Op::Right16, __m128i, __m128i>;
constexpr auto _mm256_permute4x64_epi64 = with_number<Op::Permute64, __m256i, __m256i>;
constexpr auto _mm256_cvtps_ph = with_number<Op::ToHalves, __m128i, __m256>;
constexpr auto _mm256_extracti128_si256 = with_number<Op::Extract, __m128i, __m256i>;

__m256 _mm256_floor_ps(__m256 a) { return {make(Op::Round, a.v, EightCode::kNone, EightCode::kNone, 1)}; }
[[maybe_unused]] __m256i _mm256_blend_epi32(__m256i a, __m256i b, int number) {
    return {make(Op::Blend32, a.v, b.v, EightCode::kNone, static_cast<std::uint32_t>(number))};
}
__m256i _mm256_blend_epi16(__m256i a, __m256i b, int number) {
    return {make(Op::Blend16, a.v, b.v, EightCode::kNone, static_cast<std::uint32_t>(number))};
}
__m256i _mm256_inserti128_si256(__m256i a, __m128i b, int /*unused*/) {
    return {make(Op::Insert, a.v, b.v, EightCode::kNone, 1)};
}
__m256 _mm256_cmp_ps(__m256 a, __m256 b, int how) {
    return {make(Op::CompareFloats, a.v, b.v, EightCode::kNone, static_cast<std::uint32_t>(how))};
}
__m256i _mm256_blendv_epi8(__m256i a, __m256i b, __m256i which) { return {make(Op::ChooseBytes, a.v, b.v, which.v)}; }
__m256 _mm256_blendv_ps(__m256 a, __m256 b, __m256 which) { return {make(Op::ChooseWords, a.v, b.v, which.v)}; }
__m256i _mm256_i32gather_epi32(const int* table, __m256i at, int /*unused*/) { return {code->gather(table, at.v)}; }

__m256i _mm256_castps_si256(__m256 a) { return {a.v}; }
__m256 _mm256_castsi256_ps(__m256i a) { return {a.v}; }
__m128i _mm256_castsi256_si128(__m256i a) { return {code->low_half(a.v)}; }
__m256i _mm256_castsi128_si256(__m128i a) { return {a.v}; }

__m256i _mm256_set1_epi32(int v) { return {code->same(static_cast<std::uint32_t>(v))}; }
__m256i _mm256_set1_epi16(short v) { return _mm256_set1_epi32(static_cast<std::uint16_t>(v) * 0x10001); }
__m256i _mm256_set1_epi8(char v) {
    return _mm256_set1_epi32(static_cast<int>(static_cast<std::uint8_t>(v) * 0x0101'0101u));
}
__m256 _mm256_set1_ps(float v) { return {code->same(std::bit_cast<std::uint32_t>(v))}; }
__m256i _mm256_setzero_si256() { return {code->same(0)}; }
__m256 _mm256_setzero_ps() { return {code->same(0)}; }
template <class... Byte>
EightCode::Words bytes_of(Byte... each) {
    EightCode::Words out;
    unsigned n = 0;
    for (const int byte : {static_cast<int>(each)...}) {
        out.w[n / 4] |= static_cast<std::uint32_t>(static_cast<std::uint8_t>(byte)) << (n % 4 * 8);
        n++;
    }
    return out;
}
template <class... Byte>
__m256i _mm256_setr_epi8(Byte... each) {
    static_assert(sizeof...(each) == 32);
    return {code->constant(bytes_of(each...))};
}
template <class... Byte>
__m128i _mm_setr_epi8(Byte... each) {
    static_assert(sizeof...(each) == 16);
    return {code->constant(bytes_of(each...))};
}
// Of 128 bits: the upper ones are 0.
[[maybe_unused]] __m128i _mm_setzero_si128() { return {code->same(0)}; }
__m128i _mm_set1_epi16(short v) {
    const std::uint32_t both = static_cast<std::uint16_t>(v) * 0x10001u;
    return {code->constant({{both, both, both, both}})};
}
__m128i _mm_cvtsi32_si128(int v) { return {code->constant({{static_cast<std::uint32_t>(v)}})}; }
__m128i each_byte(__m128i a, __m128i b, bool less) {
    EightCode::Words out;
    const EightCode::Words x = *code->constant_of(a.v);
    const EightCode::Words y = *code->constant_of(b.v);
    for (unsigned n = 0; n < 16; n++) {
        const std::uint32_t p = x.w[n / 4] >> (n % 4 * 8);
        const std::uint32_t q = y.w[n / 4] >> (n % 4 * 8);
        out.w[n / 4] |= ((less ? p - q : p + q) & 0xFF) << (n % 4 * 8);
    }
    return {code->constant(out)};
}
[[maybe_unused]] __m128i _mm_add_epi8(__m128i a, __m128i b) { return each_byte(a, b, false); }  // of constants only
[[maybe_unused]] __m128i _mm_sub_epi8(__m128i a, __m128i b) { return each_byte(a, b, true); }
[[maybe_unused]] __m256i _mm256_broadcastsi128_si256(__m128i a) {
    EightCode::Words out = *code->constant_of(a.v);
    std::copy_n(out.w.begin(), 4, out.w.begin() + 4);
    return {code->constant(out)};
}
int number_in(__m128i by) { return static_cast<int>(code->constant_of(by.v)->w[0]); }
__m256i _mm256_sll_epi32(__m256i a, __m128i by) { return _mm256_slli_epi32(a, number_in(by)); }
__m256i _mm256_srl_epi32(__m256i a, __m128i by) { return _mm256_srli_epi32(a, number_in(by)); }
__m256i _mm256_sra_epi32(__m256i a, __m128i by) { return _mm256_srai_epi32(a, number_in(by)); }

template <class Slow>
__m256i rarely(__m256i mask, __m256i usual, const Slow& slow) {
    return {code->rarely(mask.v, usual.v, false, [&] { return slow().v; })};
}
template <class Slow>
__m128i rarely(__m128i mask, __m128i usual, const Slow& slow) {
    return {code->rarely(mask.v, usual.v, true, [&] { return slow().v; })};
}

namespace chip {
using vitaemu::chip::Parabola, vitaemu::chip::kReciprocal, vitaemu::chip::kReciprocalRoot, vitaemu::chip::kLog2,
    vitaemu::chip::kExp2;
namespace eights {
void better_order(__m256i& a, __m256i& b) {  // more can be worked out of the second one if it is a constant
    if (code->constant_of(a.v) && !code->constant_of(b.v))
        std::swap(a, b);
}
#ifdef __aarch64__
#define VITAEMU_NOTED  // each of these is one instruction, or is noted down as one
__m256i columns_over(__m256i a, __m256i b, int by) {
    better_order(a, b);
    return {make(Op::Columns, a.v, b.v, make(Op::TurnLow, b.v), static_cast<std::uint32_t>(by))};
}
__m256i choose_bits(__m256i a, __m256i b, __m256i which) { return {make(Op::ChooseBits, a.v, b.v, which.v)}; }
constexpr auto move_each = two<Op::MoveEach, __m256i>;
constexpr auto most_unsigned = two<Op::MostUnsigned32, __m256i>;
constexpr auto above_unsigned = two<Op::AboveUnsigned32, __m256i>;
#endif
#include "hw/gpu/chip_eights.inc"
}  // namespace eights
}  // namespace chip
namespace lanes {
using vitaemu::lanes::kLog2, vitaemu::lanes::kExp2, vitaemu::lanes::kRootOfHalf, vitaemu::lanes::kInfinite,
    vitaemu::lanes::kMostExp2, vitaemu::lanes::kLeastExp2;
#include "hw/gpu/lane_eights.inc"
}  // namespace lanes

using Operation = UsseInstruction::Operation;
using From = UsseEights::From;
using To = UsseEights::To;
struct Lanes {
    const UsseRecorder& of;
    Value active;
};
using Machine = const Lanes&;
__m256i words_of(Machine machine, const From& from, std::size_t /*unused*/) { return {machine.of.word(from)}; }
__m256i there_of(Machine /*unused*/, std::uint32_t at, std::size_t /*unused*/) { return {code->there(at)}; }
void put(Machine machine, std::uint32_t at, __m256i words, const std::uint32_t* active, std::size_t /*unused*/) {
    code->put(at, active ? make(Op::ChooseBytes, code->there(at), words.v, machine.active) : words.v);
}
#include "hw/gpu/usse_kernels.inc"

template <Operation kOf>
void arithmetic(Machine machine, const UsseEights& op, const std::uint32_t* active) {
    if (op.kind == UsseEights::Kind::Twos) {
        twos_eight<kOf>(machine, op, active, 0);
    } else if (op.chip) {
        arithmetic_eight<kOf, true>(machine, op, active, 0);
    } else {
        arithmetic_eight<kOf, false>(machine, op, active, 0);
    }
}
template <Operation kOf>
void store(Machine machine, const UsseEights& op, const Value (&results)[4], const std::uint32_t* active) {
    __m256 values[4];
    for (unsigned c = 0; c < 4; c++)
        values[c].v = results[c];
    store_eight<kOf>(machine, op.later.data(), op.stored_later, values, active, 0);
}
// work<kOf>() for the operation, which is one of these
template <Operation... kOf, class Work>
void with_one_of(Operation of, const Work& work) {
    const auto done = [&]<Operation kThis>() {
        if (of != kThis)
            return false;
        work.template operator()<kThis>();
        return true;
    };
    static_cast<void>((done.template operator()<kOf>() || ...));
}
template <class Work>
void with_operation(Operation of, const Work& work) {
    with_one_of<Operation::Mad, Operation::Mul, Operation::Add, Operation::Fraction, Operation::Min, Operation::Max,
                Operation::Move, Operation::Choose, Operation::Dot, Operation::Reciprocal, Operation::ReciprocalRoot,
                Operation::Log2, Operation::Exp2>(of, work);
}
template <class Work>
void with_bitwise(Operation of, const Work& work) {
    with_one_of<Operation::And, Operation::Or, Operation::Xor, Operation::ShiftLeft, Operation::RotateLeft,
                Operation::ShiftRight, Operation::ShiftRightSigned>(of, work);
}
}  // namespace
}  // namespace recorded

void UsseRecorder::add(const UsseEights& op, EightCode::Value active) const {
    recorded::code = &code_;
    const recorded::Lanes machine{*this, active};
    static constexpr std::uint32_t kSome = 0;
    const std::uint32_t* const some = active == EightCode::kNone ? nullptr : &kSome;
    switch (op.kind) {
    case UsseEights::Kind::Each:
    case UsseEights::Kind::Twos: {
        recorded::with_operation(
            op.of, [&]<UsseInstruction::Operation kOf>() { recorded::arithmetic<kOf>(machine, op, some); });
        return;
    }
    case UsseEights::Kind::Bits: {
        recorded::with_bitwise(
            op.of, [&]<UsseInstruction::Operation kOf>() { recorded::bitwise_eight<kOf>(machine, op, some, 0); });
        return;
    }
    case UsseEights::Kind::Bytes: {
        recorded::bytes_eight(machine, op, recorded::_mm256_set1_ps(op.scale), some, 0);
        return;
    }
    case UsseEights::Kind::BytesTwos: {
        recorded::bytes_twos_eight(machine, op, recorded::_mm256_set1_ps(op.scale), some, 0);
        return;
    }
    case UsseEights::Kind::Blend: {
        recorded::blend_eight(machine, op, recorded::meets_of(op), some, 0);
        return;
    }
    default: recorded::rarer_eight(op.kind, machine, op, some, 0);
    }
}

void UsseRecorder::add(const UsseEights& first, const UsseEights& second, EightCode::Value active) const {
    recorded::code = &code_;
    const recorded::Lanes machine{*this, active};
    static constexpr std::uint32_t kSome = 0;
    const std::uint32_t* const some = active == EightCode::kNone ? nullptr : &kSome;
    // Both have read before either writes.
    EightCode::Value results[2][4];
    for (const bool other : {false, true}) {
        const UsseEights& op = other ? second : first;
        add(op, EightCode::kNone);
        std::ranges::fill(results[other], code_.same(0));
        for (unsigned n = 0; n < op.stored; n++) {
            results[other][op.to[n].channel] = code_.there(op.to[n].at);
            code_.forget(op.to[n].at);
        }
    }
    for (const bool other : {false, true}) {
        const UsseEights& op = other ? second : first;
        recorded::with_operation(
            op.of, [&]<UsseInstruction::Operation kOf>() { recorded::store<kOf>(machine, op, results[other], some); });
    }
}
#endif

}  // namespace vitaemu
