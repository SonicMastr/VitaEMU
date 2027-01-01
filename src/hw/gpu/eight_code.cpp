#include "hw/gpu/eight_code.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <stdexcept>
#include <utility>

#include "hw/gpu/chip_floats.h"
#include "hw/gpu/lanes.h"
#ifdef __aarch64__
#include "hw/gpu/eight_neon.h"
#endif

namespace vitaemu {

#if VITAEMU_EIGHTS
namespace {
using Value = EightCode::Value;
using Words = EightCode::Words;
using Op = EightOp;
constexpr Value kNone = EightCode::kNone;

#ifndef __aarch64__
// How an instruction is written: where its operands and its number go.
enum class Shape : std::uint8_t { None, Two, TwoNumber, Choice, One, OneNumber, Shift, Out };
struct Form {
    Shape shape = Shape::None;
    std::uint8_t prefix = 0;
    std::uint32_t op = 0;
    std::uint8_t digit = 0;  // of a shift
};
constexpr Form form_of(Op op) {
    switch (op) {
    case Op::Add32: return {Shape::Two, 0x66, 0x0FFE};
    case Op::And: return {Shape::Two, 0x66, 0x0FDB};
    case Op::Or: return {Shape::Two, 0x66, 0x0FEB};
    case Op::Xor: return {Shape::Two, 0x66, 0x0FEF};
    case Op::Equal32: return {Shape::Two, 0x66, 0x0F76};
    case Op::Min32: return {Shape::Two, 0x66, 0x0F3839};
    case Op::Max32: return {Shape::Two, 0x66, 0x0F383D};
    case Op::Multiply32: return {Shape::Two, 0x66, 0x0F3840};
    case Op::MultiplyWide: return {Shape::Two, 0x66, 0x0FF4};
    case Op::Add16: return {Shape::Two, 0x66, 0x0FFD};
    case Op::Add8: return {Shape::Two, 0x66, 0x0FFC};
    case Op::Equal16: return {Shape::Two, 0x66, 0x0F75};
    case Op::MultiplyAdd16: return {Shape::Two, 0x66, 0x0FF5};
    case Op::MinBytes: return {Shape::Two, 0x66, 0x0FDA};
    case Op::MaxBytes: return {Shape::Two, 0x66, 0x0FDE};
    case Op::AddFloats: return {Shape::Two, 0, 0x0F58};
    case Op::MultiplyFloats: return {Shape::Two, 0, 0x0F59};
    case Op::Sub32: return {Shape::Two, 0x66, 0x0FFA};
    case Op::Sub16: return {Shape::Two, 0x66, 0x0FF9};
    case Op::AndNot: return {Shape::Two, 0x66, 0x0FDF};
    case Op::Greater32: return {Shape::Two, 0x66, 0x0F66};
    case Op::RightEach: return {Shape::Two, 0x66, 0x0F3845};
    case Op::LeftEach: return {Shape::Two, 0x66, 0x0F3847};
    case Op::RightSignedEach: return {Shape::Two, 0x66, 0x0F3846};
    case Op::Shuffle8: return {Shape::Two, 0x66, 0x0F3800};
    case Op::MultiplyAddBytes: return {Shape::Two, 0x66, 0x0F3804};
    case Op::Pack32: return {Shape::Two, 0x66, 0x0F382B};
    case Op::Pack32Signed: return {Shape::Two, 0x66, 0x0F6B};
    case Op::Pack16: return {Shape::Two, 0x66, 0x0F67};
    case Op::LowBytes: return {Shape::Two, 0x66, 0x0F60};
    case Op::HighBytes: return {Shape::Two, 0x66, 0x0F68};
    case Op::LowHalves: return {Shape::Two, 0x66, 0x0F61};
    case Op::HighHalves: return {Shape::Two, 0x66, 0x0F69};
    case Op::SubFloats: return {Shape::Two, 0, 0x0F5C};
    case Op::DivideFloats: return {Shape::Two, 0, 0x0F5E};
    case Op::MinFloats: return {Shape::Two, 0, 0x0F5D};
    case Op::MaxFloats: return {Shape::Two, 0, 0x0F5F};
    case Op::Blend32: return {Shape::TwoNumber, 0x66, 0x0F3A02};
    case Op::Blend16: return {Shape::TwoNumber, 0x66, 0x0F3A0E};
    case Op::Insert: return {Shape::TwoNumber, 0x66, 0x0F3A38};
    case Op::CompareFloats: return {Shape::TwoNumber, 0, 0x0FC2};
    case Op::ChooseBytes: return {Shape::Choice, 0x66, 0x0F3A4C};
    case Op::ChooseWords: return {Shape::Choice, 0x66, 0x0F3A4A};
    case Op::Abs32: return {Shape::One, 0x66, 0x0F381E};
    case Op::ToFloats: return {Shape::One, 0, 0x0F5B};
    case Op::ToWhole: return {Shape::One, 0x66, 0x0F5B};
    case Op::CutToWhole: return {Shape::One, 0xF3, 0x0F5B};
    case Op::Root: return {Shape::One, 0, 0x0F51};
    case Op::FromHalves: return {Shape::One, 0x66, 0x0F3813};
    case Op::Widen16: return {Shape::One, 0x66, 0x0F3833};
    case Op::Round: return {Shape::OneNumber, 0x66, 0x0F3A08};
    case Op::Permute64: return {Shape::OneNumber, 0x66, 0x0F3A00};
    case Op::Right32: return {Shape::Shift, 0x66, 0x0F72, 2};
    case Op::Left32: return {Shape::Shift, 0x66, 0x0F72, 6};
    case Op::RightSigned32: return {Shape::Shift, 0x66, 0x0F72, 4};
    case Op::Right64: return {Shape::Shift, 0x66, 0x0F73, 2};
    case Op::Left64: return {Shape::Shift, 0x66, 0x0F73, 6};
    case Op::Right16: return {Shape::Shift, 0x66, 0x0F71, 2};
    case Op::ToHalves: return {Shape::Out, 0x66, 0x0F3A1D};
    case Op::Extract: return {Shape::Out, 0x66, 0x0F3A39};
    default: return {};
    }
}

// Writes them as AVX2's instructions, each of which takes one.
class EightPen {
public:
    static constexpr unsigned kRegisters = 16;
    using Pair = unsigned;  // which register it is
    static constexpr Pair pair(unsigned reg) { return reg; }

    explicit EightPen(x64::Emitter& to) : e_(to) {}

    void load(unsigned reg, x64::Mem from) { e_.wide({0, 0x0F10}, reg, 0, from); }
    void save(x64::Mem to, unsigned reg) { e_.wide({0, 0x0F11}, reg, 0, to); }
    void copy(unsigned to, unsigned from) { e_.wide({0, 0x0F28}, to, 0, static_cast<x64::Xmm>(from)); }
    void zero(unsigned reg) { e_.wide({0x66, 0x0FEF}, reg, reg, static_cast<x64::Xmm>(reg)); }
    // An operand that no register is kept for: the next instruction reads it itself.
    Pair borrow(x64::Mem from, bool /*same_halves*/) {
        lent_ = from;
        return kLent;
    }
    static bool may_borrow(Op op) {
        const Shape shape = form_of(op).shape;
        return shape != Shape::Shift && shape != Shape::Out;
    }

    void begin(const void* pool) {
        e_.address(x64::r14, pool);
        e_.mov(x64::rsi, 0u);
    }
    void again(x64::Emitter::Label& top) {
        e_.alu64(x64::Alu::Add, x64::rsi, 32);
        e_.alu64(x64::Alu::Cmp, x64::rsi, x64::r15);
        e_.jump(x64::If::Below, top);
    }
    void end() { e_.end_wide(); }
    void jump_if_any(unsigned mask, bool half, x64::Emitter::Label& to) {
        e_.wide({0x66, 0x0F3817}, mask, 0, static_cast<x64::Xmm>(mask), half);
        e_.jump(x64::If::NotEqual, to);
    }
    void gather(unsigned to, const void* table, unsigned index, unsigned mask) {
        e_.address(x64::rax, table);
        e_.wide({0x66, 0x0F76}, mask, mask, static_cast<x64::Xmm>(mask));
        e_.gather(static_cast<x64::Xmm>(to), x64::rax, static_cast<x64::Xmm>(index), static_cast<x64::Xmm>(mask));
    }

    // to = a op b, or op b if it has one operand; c is what chooses.
    void work(Op op, unsigned to, Pair a, Pair b, Pair c, std::uint32_t number, bool /*full*/, bool /*plain*/) {
        const Form form = form_of(op);
        const x64::Emitter::Wide what{form.prefix, form.op, op == Op::Permute64};
        switch (form.shape) {
        case Shape::Shift: e_.wide(what, form.digit, to, static_cast<x64::Xmm>(b)); break;
        case Shape::Out: e_.wide(what, b, 0, static_cast<x64::Xmm>(to)); break;
        default: b == kLent ? e_.wide(what, to, a, lent_) : e_.wide(what, to, a, static_cast<x64::Xmm>(b));
        }
        if (form.shape == Shape::Choice) {
            e_.byte(c << 4);
        } else if (form.shape != Shape::Two && form.shape != Shape::One) {
            e_.byte(number & 0xFF);
        }
    }

private:
    static constexpr Pair kLent = kRegisters;
    x64::Emitter& e_;
    x64::Mem lent_{x64::none};
};
#endif

constexpr bool has_two(Op op) { return op >= Op::Add32 && op <= Op::Columns; }
constexpr bool has_three(Op op) { return op >= Op::ChooseBytes && op <= Op::Columns; }
constexpr bool chooses(Op op) { return op == Op::ChooseBytes || op == Op::ChooseWords; }
constexpr bool in_any_order(Op op) { return op >= Op::Add32 && op <= Op::MultiplyFloats; }
constexpr bool is_leaf(Op op) { return op == Op::Constant || op == Op::Load; }

Words all_of(std::uint32_t word) {
    Words out;
    out.w.fill(word);
    return out;
}
bool is_all(const Words& words, std::uint32_t word) {
    return std::ranges::all_of(words.w, [&](std::uint32_t w) { return w == word; });
}
// Which 16-bit halves of eight lanes come together at the start (usse_kernels.inc)
constexpr Words kLowHalves{{0x05040100, 0x0D0C0908, ~0u, ~0u, 0x05040100, 0x0D0C0908, ~0u, ~0u}};
constexpr Words kHighHalves{{0x07060302, 0x0F0E0B0A, ~0u, ~0u, 0x07060302, 0x0F0E0B0A, ~0u, ~0u}};
}  // namespace

VITAEMU_AVX2 Words EightCode::work_out(EightOp op, const Words& first, const Words& second, const Words& third,
                                       std::uint32_t number) {
    const auto at = [](const Words& w)
                        VITAEMU_AVX2 { return _mm256_load_si256(reinterpret_cast<const __m256i*>(w.w.data())); };
    const auto floats = [](__m256i v) VITAEMU_AVX2 { return _mm256_castsi256_ps(v); };
    const auto low = [](__m256i v) VITAEMU_AVX2 { return _mm256_castsi256_si128(v); };
    const __m256i a = at(first);
    const __m256i b = at(second);
    const __m256i c = at(third);
    const __m128i by = _mm_cvtsi32_si128(static_cast<int>(number));
    Words out;
    const auto whole = [&](__m256i v) VITAEMU_AVX2 { _mm256_store_si256(reinterpret_cast<__m256i*>(out.w.data()), v); };
    const auto part = [&](__m128i v) VITAEMU_AVX2 { _mm_store_si128(reinterpret_cast<__m128i*>(out.w.data()), v); };
    const auto parts = [&](__m256 v) VITAEMU_AVX2 { whole(_mm256_castps_si256(v)); };
    switch (op) {
    case Op::Add32: whole(_mm256_add_epi32(a, b)); break;
    case Op::And: whole(_mm256_and_si256(a, b)); break;
    case Op::Or: whole(_mm256_or_si256(a, b)); break;
    case Op::Xor: whole(_mm256_xor_si256(a, b)); break;
    case Op::Equal32: whole(_mm256_cmpeq_epi32(a, b)); break;
    case Op::Min32: whole(_mm256_min_epi32(a, b)); break;
    case Op::Max32: whole(_mm256_max_epi32(a, b)); break;
    case Op::Multiply32: whole(_mm256_mullo_epi32(a, b)); break;
    case Op::MultiplyWide: whole(_mm256_mul_epu32(a, b)); break;
    case Op::Add16: whole(_mm256_add_epi16(a, b)); break;
    case Op::Add8: whole(_mm256_add_epi8(a, b)); break;
    case Op::Equal16: whole(_mm256_cmpeq_epi16(a, b)); break;
    case Op::MultiplyAdd16: whole(_mm256_madd_epi16(a, b)); break;
    case Op::MinBytes: whole(_mm256_min_epu8(a, b)); break;
    case Op::MaxBytes: whole(_mm256_max_epu8(a, b)); break;
    case Op::AddFloats: parts(_mm256_add_ps(floats(a), floats(b))); break;
    case Op::MultiplyFloats: parts(_mm256_mul_ps(floats(a), floats(b))); break;
    case Op::Sub32: whole(_mm256_sub_epi32(a, b)); break;
    case Op::Sub16: whole(_mm256_sub_epi16(a, b)); break;
    case Op::AndNot: whole(_mm256_andnot_si256(a, b)); break;
    case Op::Greater32: whole(_mm256_cmpgt_epi32(a, b)); break;
    case Op::RightEach: whole(_mm256_srlv_epi32(a, b)); break;
    case Op::LeftEach: whole(_mm256_sllv_epi32(a, b)); break;
    case Op::RightSignedEach: whole(_mm256_srav_epi32(a, b)); break;
    case Op::Shuffle8: whole(_mm256_shuffle_epi8(a, b)); break;
    case Op::MultiplyAddBytes: whole(_mm256_maddubs_epi16(a, b)); break;
    case Op::Pack32: whole(_mm256_packus_epi32(a, b)); break;
    case Op::Pack32Signed: whole(_mm256_packs_epi32(a, b)); break;
    case Op::Pack16: whole(_mm256_packus_epi16(a, b)); break;
    case Op::LowBytes: whole(_mm256_unpacklo_epi8(a, b)); break;
    case Op::HighBytes: whole(_mm256_unpackhi_epi8(a, b)); break;
    case Op::LowHalves: whole(_mm256_unpacklo_epi16(a, b)); break;
    case Op::HighHalves: whole(_mm256_unpackhi_epi16(a, b)); break;
    case Op::SubFloats: parts(_mm256_sub_ps(floats(a), floats(b))); break;
    case Op::DivideFloats: parts(_mm256_div_ps(floats(a), floats(b))); break;
    case Op::MinFloats: parts(_mm256_min_ps(floats(a), floats(b))); break;
    case Op::MaxFloats: parts(_mm256_max_ps(floats(a), floats(b))); break;
    case Op::Blend32:
        for (unsigned n = 0; n < 8; n++)
            out.w[n] = (number >> n & 1 ? second : first).w[n];
        break;
    case Op::Blend16:
        for (unsigned n = 0; n < 8; n++) {
            const std::uint32_t which = number >> (n % 4 * 2) & 3;
            const std::uint32_t mask = (which & 1 ? 0xFFFF : 0) | (which & 2 ? 0xFFFF'0000 : 0);
            out.w[n] = (first.w[n] & ~mask) | (second.w[n] & mask);
        }
        break;
    case Op::Insert: whole(_mm256_inserti128_si256(a, low(b), 1)); break;
    case Op::CompareFloats:
        switch (number) {
        case _CMP_UNORD_Q: parts(_mm256_cmp_ps(floats(a), floats(b), _CMP_UNORD_Q)); break;
        case _CMP_EQ_OQ: parts(_mm256_cmp_ps(floats(a), floats(b), _CMP_EQ_OQ)); break;
        case _CMP_ORD_Q: parts(_mm256_cmp_ps(floats(a), floats(b), _CMP_ORD_Q)); break;
        case _CMP_GT_OQ: parts(_mm256_cmp_ps(floats(a), floats(b), _CMP_GT_OQ)); break;
        case _CMP_LT_OQ: parts(_mm256_cmp_ps(floats(a), floats(b), _CMP_LT_OQ)); break;
        case _CMP_GE_OQ: parts(_mm256_cmp_ps(floats(a), floats(b), _CMP_GE_OQ)); break;
        case _CMP_NGE_UQ: parts(_mm256_cmp_ps(floats(a), floats(b), _CMP_NGE_UQ)); break;
        default: throw std::logic_error("a comparison that no shader needs");
        }
        break;
    case Op::ChooseBytes: whole(_mm256_blendv_epi8(a, b, c)); break;
    case Op::ChooseWords: parts(_mm256_blendv_ps(floats(a), floats(b), floats(c))); break;
    case Op::Abs32: whole(_mm256_abs_epi32(a)); break;
    case Op::ToFloats: parts(_mm256_cvtepi32_ps(a)); break;
    case Op::ToWhole: whole(_mm256_cvtps_epi32(floats(a))); break;
    case Op::CutToWhole: whole(_mm256_cvttps_epi32(floats(a))); break;
    case Op::Root: parts(_mm256_sqrt_ps(floats(a))); break;
    case Op::FromHalves: parts(_mm256_cvtph_ps(low(a))); break;
    case Op::Widen16: whole(_mm256_cvtepu16_epi32(low(a))); break;
    case Op::Round:
        if (number != 1)
            throw std::logic_error("a way to round that no shader needs");
        parts(_mm256_floor_ps(floats(a)));
        break;
    case Op::Permute64:
        for (unsigned n = 0; n < 4; n++)
            std::copy_n(&first.w[2 * (number >> (2 * n) & 3)], 2, &out.w[2 * n]);
        break;
    case Op::Right32: whole(_mm256_srl_epi32(a, by)); break;
    case Op::Left32: whole(_mm256_sll_epi32(a, by)); break;
    case Op::RightSigned32: whole(_mm256_sra_epi32(a, by)); break;
    case Op::Right64: whole(_mm256_srl_epi64(a, by)); break;
    case Op::Left64: whole(_mm256_sll_epi64(a, by)); break;
    case Op::Right16: whole(_mm256_srl_epi16(a, by)); break;
    case Op::ToHalves: part(_mm256_cvtps_ph(floats(a), 0)); break;
    case Op::Extract: part(_mm256_extracti128_si256(a, 1)); break;
#ifdef __aarch64__
    case Op::Columns: whole(chip::eights::columns_over(a, b, static_cast<int>(number))); break;
    case Op::ChooseBits: whole(chip::eights::choose_bits(a, b, c)); break;
    case Op::MoveEach: whole(chip::eights::move_each(a, b)); break;
    case Op::MostUnsigned32: whole(chip::eights::most_unsigned(a, b)); break;
    case Op::AboveUnsigned32: whole(chip::eights::above_unsigned(a, b)); break;
    case Op::TurnLow:
        for (unsigned n = 0; n < 8; n++)
            out.w[n] = __builtin_arm_rbit(first.w[n]) >> 14;
        break;
#endif
    default: throw std::logic_error("no instruction to work out");
    }
    _mm256_zeroupper();
    return out;
}

EightCode::EightCode(std::uint32_t spare, unsigned room) : spare_(spare), room_(room) {
    first_.fill(kNone);
    nodes_.reserve(4096);
}

bool EightCode::nothing_in(const Words& words, bool half) {
    return std::all_of(words.w.begin(), words.w.begin() + (half ? 4 : 8), [](std::uint32_t w) { return w == 0; });
}

EightCode::Value EightCode::add(const Node& node) {
    auto hash = static_cast<std::uint32_t>(node.op);
    for (const std::uint32_t part :
         {std::uint32_t{node.a}, std::uint32_t{node.b}, std::uint32_t{node.c}, node.number}) {
        hash = (hash ^ part) * 0x9E37'79B1u;
        hash ^= hash >> 15;
    }
    Value& first = first_[hash % first_.size()];
    for (Value v = first; v != kNone; v = nodes_[v].next) {
        const Node& n = nodes_[v];
        if (n.op == node.op && n.a == node.a && n.b == node.b && n.c == node.c && n.number == node.number &&
            (!n.region || n.region == region_))
            return v;
    }
    if (nodes_.size() >= 60000)
        throw TooMuch();
    const auto made = static_cast<Value>(nodes_.size());
    nodes_.push_back(node);
    nodes_.back().next = first;
    nodes_.back().region = is_leaf(node.op) ? std::uint16_t{0} : region_;
    first = made;
    return made;
}

EightCode::Value EightCode::constant(const Words& words) {
    const auto at = std::ranges::find(constants_, words) - constants_.begin();
    if (static_cast<std::size_t>(at) == constants_.size())
        constants_.push_back(words);
    return add({Op::Constant, false, 0, kNone, kNone, kNone, static_cast<std::uint32_t>(at)});
}
EightCode::Value EightCode::same(std::uint32_t word) { return constant(all_of(word)); }
EightCode::Value EightCode::load(std::uint32_t at, bool each) {
    return add({Op::Load, false, 0, each ? Value{1} : Value{0}, kNone, kNone, at});
}

EightCode::Value EightCode::gather(const void* table, Value index) {
    const auto at = std::ranges::find(tables_, table) - tables_.begin();
    if (static_cast<std::size_t>(at) == tables_.size())
        tables_.push_back(table);
    if (const Words* const known = constant_of(index)) {
        Words out;
        for (unsigned n = 0; n < 8; n++) {
            std::memcpy(&out.w[n],
                        static_cast<const std::byte*>(table) +
                            4 * static_cast<std::ptrdiff_t>(static_cast<std::int32_t>(known->w[n])),
                        4);
        }
        return constant(out);
    }
    return add({Op::Gather, false, 0, index, kNone, kNone, static_cast<std::uint32_t>(at)});
}

EightCode::Value EightCode::make(EightOp op, Value a, Value b, Value c, std::uint32_t number) {
    const Words* const ka = constant_of(a);
    const Words* const kb = b == kNone ? nullptr : constant_of(b);
    const Words* const kc = c == kNone ? nullptr : constant_of(c);
    if (ka && (b == kNone || kb) && (c == kNone || kc)) {
        static constexpr Words kNothing{};
        return constant(work_out(op, *ka, kb ? *kb : kNothing, kc ? *kc : kNothing, number));
    }
    if (in_any_order(op) && (ka || (!kb && a > b)))  // a constant comes second
        std::swap(a, b);
    if (const Value found = simpler(op, a, b, c, number); found != kNone)
        return found;
    return add({op, false, 0, a, b, c, number});
}

// The halves of eight lanes that lie together in the lower 128 bits: found again if they came from there.
EightCode::Value EightCode::halves_of(Value words, bool high) {
    const Node n = nodes_[words];
    const auto part = [&](Value v) -> Value {  // what v has in those halves, if it is known
        const Node& p = nodes_[v];
        if (p.op == Op::Widen16)
            return high ? same(0) : p.a;
        if (p.op == Op::Left32 && p.number == 16 && nodes_[p.a].op == Op::Widen16)
            return high ? nodes_[p.a].a : same(0);
        return kNone;
    };
    if (const Value own = part(words); own != kNone)
        return own;
    if (n.op == Op::Blend16 && (n.number == 0x55 || n.number == 0xAA))
        return halves_of((n.number == 0x55) == high ? n.a : n.b, high);
    if (n.op == Op::Or) {
        const Value a = part(n.a);
        const Value b = part(n.b);
        if (a != kNone && b != kNone) {
            if (const Words* const known = constant_of(a); known && nothing_in(*known, true))
                return b;
            if (const Words* const known = constant_of(b); known && nothing_in(*known, true))
                return a;
        }
    }
    const Value turned = add({Op::Shuffle8, false, 0, words, constant(high ? kHighHalves : kLowHalves)});
    return add({Op::Permute64, false, 0, turned, kNone, kNone, 8});
}

// A value there is already, or one that takes less; or none.
EightCode::Value EightCode::simpler(EightOp op, Value a, Value b, Value c, std::uint32_t number) {
    const Words* const ka = constant_of(a);
    const Words* const kb = b == kNone ? nullptr : constant_of(b);
    const Words* const kc = c == kNone ? nullptr : constant_of(c);
    const bool nothing = kb && is_all(*kb, 0);
    const auto each = [&](Op by, unsigned most) -> Value {  // shifts by the same number in every lane
        if (!kb || !is_all(*kb, kb->w[0]))
            return kNone;
        if (kb->w[0] > most)
            return by == Op::RightSigned32 ? make(by, a, kNone, kNone, most) : same(0);
        return make(by, a, kNone, kNone, kb->w[0]);
    };
    switch (op) {
    case Op::Add32: return nothing ? a : kNone;
    case Op::Sub32:
        if (a == b)
            return same(0);
        if (kb && !ka) {
            Words less = *kb;
            for (std::uint32_t& w : less.w)
                w = 0u - w;
            return make(Op::Add32, a, constant(less));
        }
        return kNone;
    case Op::And:
        if (nothing)
            return same(0);
        return a == b || (kb && is_all(*kb, ~0u)) ? a : kNone;
    case Op::Or:
        if (nothing || a == b)
            return a;
        return kb && is_all(*kb, ~0u) ? same(~0u) : kNone;
    case Op::Xor:
        if (nothing)
            return a;
        return a == b ? same(0) : kNone;
    case Op::AndNot:
        if (ka) {
            Words other = *ka;
            for (std::uint32_t& w : other.w)
                w = ~w;
            return make(Op::And, b, constant(other));
        }
        return nothing ? same(0) : kNone;
    case Op::Min32:
    case Op::Max32: return a == b ? a : kNone;
    case Op::RightEach: return each(Op::Right32, 31);
    case Op::LeftEach: return each(Op::Left32, 31);
    case Op::RightSignedEach: return each(Op::RightSigned32, 31);
    case Op::Right32:
    case Op::Left32:
    case Op::RightSigned32:
    case Op::Right64:
    case Op::Left64:
    case Op::Right16: return number ? kNone : a;
    case Op::Blend32:
    case Op::Blend16:
        if (a == b || !(number & 0xFF))
            return a;
        return (number & 0xFF) == 0xFF ? b : kNone;
    case Op::ChooseBytes:
    case Op::ChooseWords: {
        if (a == b)
            return a;
        if (!kc)
            return kNone;
        std::uint32_t which = 0;
        for (unsigned n = 0; n < 8; n++) {
            std::uint32_t signs = kc->w[n] & 0x8080'8080;
            if (op == Op::ChooseWords)  // a word by its highest bit alone
                signs = kc->w[n] >> 31 ? 0x8080'8080 : 0;
            if (signs && signs != 0x8080'8080)
                return kNone;
            which |= signs ? 1u << n : 0;
        }
        return make(Op::Blend32, a, b, kNone, which);
    }
    case Op::Extract: return nodes_[a].op == Op::Insert ? nodes_[a].b : kNone;
    default: return kNone;
    }
}

EightCode::Value EightCode::low_half(Value v) {
    const Node n = nodes_[v];
    if (n.op == Op::Insert)
        return low_half(n.a);
    if (n.op == Op::Permute64 && n.number == 8 && nodes_[n.a].op == Op::Shuffle8) {
        if (const Words* const how = constant_of(nodes_[n.a].b); how && (*how == kLowHalves || *how == kHighHalves))
            return halves_of(nodes_[n.a].a, *how == kHighHalves);
    }
    return v;
}

EightCode::Value EightCode::end_slow(Value mask, Value usual, bool half, Value result, const void* what) {
    const std::uint16_t region = std::exchange(region_, std::uint16_t{0});
    if (nodes_.size() >= 60000)
        throw TooMuch();
    nodes_.push_back({Op::Rarely, half, 0, mask, usual, result, region});
    known_rarely_.push_back({what, mask, usual, static_cast<Value>(nodes_.size() - 1)});
    return known_rarely_.back().value;
}
EightCode::Value EightCode::rarely_before(Value mask, Value usual, const void* what) const {
    const auto it = std::ranges::find_if(
        known_rarely_, [&](const KnownRarely& k) { return k.what == what && k.mask == mask && k.usual == usual; });
    return it == known_rarely_.end() ? kNone : it->value;
}

EightCode::Value EightCode::there(std::uint32_t at) {
    if (const auto it = now_.find(at); it != now_.end())
        return it->second;
    if (const auto it = starts_.find(at); it != starts_.end())
        return it->second;
    return load(at, true);
}
void EightCode::put(std::uint32_t at, Value value) {
    if (now_.insert_or_assign(at, value).second && std::ranges::find(order_, at) == order_.end())
        order_.push_back(at);
}

// Gives the values registers, one instruction after the other: whoever has to make room is the one that is
// needed again last.
class EightWriter {
public:
    EightWriter(EightCode& code, x64::Emitter& to) : code_(code), nodes_(code.nodes_), e_(to), pen_(to) {}
    const std::uint8_t* write(const std::uint8_t* leave);

private:
    using Node = EightCode::Node;
    static constexpr std::uint32_t kNever = ~0u;
    static constexpr unsigned kRegisters = EightPen::kRegisters, kSlots = 64;
    static constexpr std::uint8_t kNowhere = 0xFF;
    struct State {
        std::array<Value, kRegisters> reg;
        std::array<Value, kSlots> slot;
    };
    struct Store {
        std::uint32_t at;
        Value value;
    };
    struct Slow {  // what is done where a Rarely has something in its mask
        x64::Emitter::Label start;
        const std::uint8_t* back = nullptr;
        State before{}, after{};
        std::uint16_t region = 0;
        unsigned to = 0;
        Value result = 0;
    };

    template <class Work>
    static void each_operand(const Node& n, const Work& work) {
        if (n.op == Op::Load)
            return;
        for (const Value v : {n.a, n.b, n.c}) {
            if (v != kNone)
                work(v);
        }
    }
    void find_uses();
    // later: not counting the instruction that is being written.
    std::uint32_t next_use(Value v, bool later = false) {
        const std::size_t from = at_ + later;
        if (slow_) {
            for (std::size_t n = from; n < slow_list_->size(); n++) {
                bool used = false;
                each_operand(nodes_[(*slow_list_)[n]], [&](Value o) { used |= o == v; });
                if (used)
                    return static_cast<std::uint32_t>(n);
            }
            const auto stays = [&](const auto& where) {
                return std::find(where.begin(), where.end(), v) != where.end();
            };
            return v == slow_->result || stays(slow_->after.reg) || stays(slow_->after.slot) ? 0x8000'0000 : kNever;
        }
        std::uint32_t& n = next_[v];
        while (n < first_use_[v + 1] && uses_[n] < at_)
            n++;
        for (std::uint32_t k = n; k < first_use_[v + 1]; k++) {
            if (uses_[k] >= from)
                return uses_[k];
        }
        return kNever;
    }
    x64::Mem home(Value v) const;  // base none: it has none
    void give_up(unsigned reg);
    unsigned room(std::uint32_t busy);  // a register that is free by then
    unsigned need(Value v, std::uint32_t busy);
    void take(unsigned reg, Value v) {
        state_.reg[reg] = v;
        where_[v] = static_cast<std::uint8_t>(reg);
    }
    void copy_in(unsigned reg, Value v);
    void let_registers_go(const Node& n);
    void let_slots_go(const Node& n);
    bool is_mask(Value v, unsigned deep) const;
    void write_node(Value id);
    void write_rarely(Value id);
    void write_store(const Store& store);
    void write_slow(Slow& slow);

    EightCode& code_;
    const std::vector<Node>& nodes_;
    x64::Emitter& e_;
    EightPen pen_;
    std::vector<Store> stores_;
    std::vector<Value> list_, loads_;
    std::vector<std::vector<Value>> slow_lists_;
    std::vector<std::uint32_t> first_use_, uses_, next_;
    std::vector<std::uint32_t> pool_;  // where a constant is, from r14
    std::vector<bool> gone_;           // loads whose place in memory has something else by now
    std::vector<std::uint8_t> where_;
    State state_{};
    std::vector<Slow> slows_;
    const Slow* slow_ = nullptr;  // which is being written
    const std::vector<Value>* slow_list_ = nullptr;
    std::size_t at_ = 0;
};

void EightWriter::find_uses() {
    std::vector<bool> used(nodes_.size());
    for (const std::uint32_t at : code_.order_) {
        if (const auto it = code_.now_.find(at); it != code_.now_.end()) {
            const Node& n = nodes_[it->second];
            if (n.op == Op::Load && n.a && n.number == at)
                continue;  // it is there already
            stores_.push_back({at, it->second});
            used[it->second] = true;
        }
    }
    slow_lists_.resize(code_.regions_ + 1u);
    for (std::size_t v = nodes_.size(); v-- > 0;) {
        if (used[v]) {
            each_operand(nodes_[v], [&](Value o) { used[o] = true; });
            if (nodes_[v].op == Op::Load) {
                loads_.push_back(static_cast<Value>(v));
            } else if (nodes_[v].op != Op::Constant) {
                (nodes_[v].region ? slow_lists_[nodes_[v].region] : list_).push_back(static_cast<Value>(v));
            }
        }
    }
    std::ranges::reverse(list_);
    for (auto& list : slow_lists_)
        std::ranges::reverse(list);

    // Where each value is used: a Rarely uses what its slow part does.
    const auto each_use = [&](auto&& work) {
        for (std::uint32_t n = 0; n < list_.size(); n++) {
            const Node& node = nodes_[list_[n]];
            each_operand(node, [&](Value v) {
                if (!nodes_[v].region)
                    work(v, n);
            });
            if (node.op == Op::Rarely) {
                for (const Value slow : slow_lists_[node.number]) {
                    each_operand(nodes_[slow], [&](Value v) {
                        if (!nodes_[v].region)
                            work(v, n);
                    });
                }
            }
        }
        for (std::uint32_t n = 0; n < stores_.size(); n++)
            work(stores_[n].value, static_cast<std::uint32_t>(list_.size()) + n);
    };
    first_use_.assign(nodes_.size() + 1, 0);
    each_use([&](Value v, std::uint32_t) { first_use_[v + 1u]++; });
    for (std::size_t v = 0; v < nodes_.size(); v++)
        first_use_[v + 1] += first_use_[v];
    uses_.resize(first_use_.back());
    next_ = first_use_;
    each_use([&](Value v, std::uint32_t n) { uses_[next_[v]++] = n; });
    std::copy_n(first_use_.begin(), nodes_.size(), next_.begin());
}

x64::Mem EightWriter::home(Value v) const {
    const Node& n = nodes_[v];
    if (n.op == Op::Constant)
        return {x64::r14, static_cast<std::int32_t>(pool_[n.number])};
    if (n.op == Op::Load && !gone_[v]) {
        return n.a ? x64::Mem{x64::rbx, static_cast<std::int32_t>(n.number), x64::rsi}
                   : x64::Mem{x64::rbx, static_cast<std::int32_t>(n.number)};
    }
    if (const auto it = std::ranges::find(state_.slot, v); it != state_.slot.end())
        return {x64::rbx, static_cast<std::int32_t>(code_.spare_ + 32 * (it - state_.slot.begin()))};
    return {x64::none};
}

void EightWriter::give_up(unsigned reg) {
    const Value v = state_.reg[reg];
    if (v == kNone)
        return;
    if (next_use(v) != kNever && home(v).base == x64::none) {
        const auto free = std::find(state_.slot.begin(), state_.slot.begin() + std::min(code_.room_, kSlots), kNone);
        if (free == state_.slot.begin() + std::min(code_.room_, kSlots))
            throw EightCode::TooMuch();
        *free = v;
        pen_.save(home(v), reg);
    }
    state_.reg[reg] = kNone;
    where_[v] = kNowhere;
}

unsigned EightWriter::room(std::uint32_t busy) {
    unsigned best = kRegisters;
    std::uint32_t last = 0;
    for (unsigned r = 0; r < kRegisters; r++) {
        if (busy >> r & 1)
            continue;
        if (state_.reg[r] == kNone)
            return r;
        if (const std::uint32_t next = next_use(state_.reg[r]); best == kRegisters || next > last) {
            best = r;
            last = next;
        }
    }
    give_up(best);
    return best;
}

void EightWriter::copy_in(unsigned reg, Value v) {
    if (const Words* const known = code_.constant_of(v); known && is_all(*known, 0)) {
        pen_.zero(reg);
        return;
    }
    pen_.load(reg, home(v));
}

unsigned EightWriter::need(Value v, std::uint32_t busy) {
    if (where_[v] != kNowhere)
        return where_[v];
    const unsigned reg = room(busy);
    copy_in(reg, v);
    take(reg, v);
    return reg;
}

void EightWriter::let_registers_go(const Node& n) {
    each_operand(n, [&](Value v) {
        if (where_[v] != kNowhere && next_use(v) == kNever) {
            state_.reg[where_[v]] = kNone;
            where_[v] = kNowhere;
        }
    });
}
void EightWriter::let_slots_go(const Node& n) {
    each_operand(n, [&](Value v) {
        if (const auto it = std::ranges::find(state_.slot, v); it != state_.slot.end() && next_use(v) == kNever)
            *it = kNone;
    });
}

// Whether all bits of each word are the same.
bool EightWriter::is_mask(Value v, unsigned deep) const {
    const Node& n = nodes_[v];
    switch (n.op) {
    case Op::Constant:
        return std::all_of(code_.constants_[n.number].w.begin(), code_.constants_[n.number].w.end(),
                           [](std::uint32_t w) { return w == 0 || w == ~0u; });
    case Op::Equal32:
    case Op::Greater32:
    case Op::AboveUnsigned32:
    case Op::CompareFloats: return true;
    case Op::And:
    case Op::Or:
    case Op::Xor:
    case Op::AndNot: return deep && is_mask(n.a, deep - 1) && is_mask(n.b, deep - 1);
    default: return false;
    }
}

void EightWriter::write_node(Value id) {
    const Node& n = nodes_[id];
    if (n.op == Op::Gather) {
        const unsigned index = need(n.a, 0);
        const unsigned to = room(1u << index);
#ifdef __aarch64__
        pen_.gather(to, code_.tables_[n.number], index);
#else
        pen_.gather(to, code_.tables_[n.number], index, room(1u << index | 1u << to));
#endif
        at_++;
        let_registers_go(n);
        let_slots_go(n);
        take(to, id);
        return;
    }
    Value first = n.a;
    Value second = n.b;
    if (!has_two(n.op)) {
        second = n.a;
        first = kNone;
    } else if (in_any_order(n.op) && where_[first] == kNowhere && where_[second] != kNowhere) {
        std::swap(first, second);
    }
    std::uint32_t busy = 0;
    for (const Value v : {n.a, n.b, n.c}) {
        if (v != kNone && where_[v] != kNowhere)
            busy |= 1u << where_[v];
    }
    const auto placed = [&](Value v) {
        const unsigned reg = need(v, busy);
        busy |= 1u << reg;
        return reg;
    };
    const unsigned a = first == kNone ? 0 : placed(first);
    const unsigned c = has_three(n.op) ? placed(n.c) : 0;
    // The second one can come from memory, if nobody else wants it soon.
    const bool in_register = where_[second] != kNowhere || !EightPen::may_borrow(n.op) ||
                             (nodes_[second].op != Op::Constant && next_use(second, true) != kNever);
    const Words* const known = code_.constant_of(second);
    const EightPen::Pair b =
        in_register ? EightPen::pair(placed(second))
                    : pen_.borrow(home(second),
                                  known && std::equal(known->w.begin(), known->w.begin() + 4, known->w.begin() + 4));
    at_++;
    let_registers_go(n);
    const unsigned to = room(0);
    const bool plain = known && std::ranges::all_of(known->w, [](std::uint32_t w) {
                           return !((w & 0x7070'7070) & ~((w >> 7 & 0x0101'0101) * 0x70));
                       });
    pen_.work(n.op, to, EightPen::pair(a), b, EightPen::pair(c), n.number, chooses(n.op) && is_mask(n.c, 4), plain);
    let_slots_go(n);
    take(to, id);
}

void EightWriter::write_rarely(Value id) {
    const Node& n = nodes_[id];
    const unsigned usual = need(n.b, where_[n.a] == kNowhere ? 0 : 1u << where_[n.a]);
    const unsigned mask = need(n.a, 1u << usual);
    unsigned to = usual;
    if (next_use(n.b, true) != kNever) {
        to = room(1u << usual | 1u << mask);
        pen_.copy(to, usual);
    }
    Slow& slow = slows_.emplace_back();
    pen_.jump_if_any(mask, n.half, slow.start);
    slow.back = e_.here();
    slow.before = state_;
    slow.region = static_cast<std::uint16_t>(n.number);
    slow.to = to;
    slow.result = n.c;
    at_++;
    let_registers_go(n);
    let_slots_go(n);
    for (const Value v : slow_lists_[n.number]) {
        let_registers_go(nodes_[v]);
        let_slots_go(nodes_[v]);
    }
    take(to, id);
    slow.after = state_;
    slow.after.reg[to] = kNone;
}

void EightWriter::write_slow(Slow& slow) {
    e_.bind(slow.start);
    std::ranges::fill(where_, kNowhere);
    state_ = slow.before;
    for (unsigned r = 0; r < kRegisters; r++) {
        if (state_.reg[r] != kNone)
            where_[state_.reg[r]] = static_cast<std::uint8_t>(r);
    }
    slow_ = &slow;
    slow_list_ = &slow_lists_[slow.region];
    at_ = 0;
    for (const Value v : *slow_list_)
        write_node(v);
    if (const unsigned from = need(slow.result, 0); from != slow.to)
        pen_.copy(slow.to, from);
    for (unsigned r = 0; r < kRegisters; r++) {
        if (r != slow.to && slow.after.reg[r] != kNone && state_.reg[r] != slow.after.reg[r])
            copy_in(r, slow.after.reg[r]);
    }
    e_.jump_to(slow.back);
    slow_ = nullptr;
}

void EightWriter::write_store(const Store& store) {
    const unsigned from = need(store.value, 0);
    at_++;
    // What was there before may be wanted elsewhere yet.
    for (const Value v : loads_) {
        if (nodes_[v].a && nodes_[v].number == store.at && next_use(v) != kNever) {
            need(v, 1u << from);
            gone_[v] = true;
        }
    }
    pen_.save(x64::Mem{x64::rbx, static_cast<std::int32_t>(store.at), x64::rsi}, from);
    const Node only{Op::Add32, false, 0, store.value};
    let_registers_go(only);
    let_slots_go(only);
}

const std::uint8_t* EightWriter::write(const std::uint8_t* leave) {
    find_uses();
    e_.align(32);
    const std::uint8_t* const pool = e_.here();
    pool_.assign(code_.constants_.size(), 0);
    for (std::size_t v = 0; v < nodes_.size(); v++) {
        if (nodes_[v].op == Op::Constant) {
            bool wanted = first_use_[v] != first_use_[v + 1];
            for (const auto& list : slow_lists_) {
                for (std::size_t n = 0; !wanted && n < list.size(); n++)
                    each_operand(nodes_[list[n]], [&](Value o) { wanted |= o == v; });
            }
            if (!wanted)
                continue;
            pool_[nodes_[v].number] = static_cast<std::uint32_t>(e_.here() - pool);
            for (const std::uint32_t w : code_.constants_[nodes_[v].number].w)
                e_.word(w);
        }
    }
    gone_.assign(nodes_.size(), false);
    where_.assign(nodes_.size(), kNowhere);
    state_.reg.fill(kNone);
    state_.slot.fill(kNone);

    const std::uint8_t* const start = e_.here();
    pen_.begin(pool);
    x64::Emitter::Label top;
    e_.bind(top);
    slows_.reserve(list_.size());
    for (const Value v : list_)
        nodes_[v].op == Op::Rarely ? write_rarely(v) : write_node(v);
    for (const Store& store : stores_)
        write_store(store);
    pen_.again(top);
    pen_.end();
    e_.mov(x64::rax, 0u);
    e_.jump_to(leave);
    gone_.assign(nodes_.size(), false);  // the stores come after all of these
    for (Slow& slow : slows_)
        write_slow(slow);
    return start;
}

const std::uint8_t* EightCode::write(x64::Emitter& to, const std::uint8_t* leave) {
    return EightWriter(*this, to).write(leave);
}
#endif

}  // namespace vitaemu
