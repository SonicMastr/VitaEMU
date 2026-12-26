// Instructions of the processor that runs the GPU's microkernel, for programs of our own.
#pragma once

#include <array>
#include <cstdint>
#include <initializer_list>

namespace event_code {

using Code = std::array<std::uint32_t, 2>;  // high, low

// Registers by number: temporaries, then primary and shared ones, and numbers
struct Arg {
    unsigned bank;  // 0 temporary, 2 primary, 3 shared, 4 a number, 5 by the first index, 6 the first index itself
    std::uint32_t n;
};
inline Arg r(unsigned n) { return {0, n}; }
inline Arg pa(unsigned n) { return {2, n}; }
inline Arg sa(unsigned n) { return {3, n}; }
inline Arg num(std::uint32_t n) { return {4, n}; }
inline Arg by_index(unsigned bank, unsigned more) { return {5, bank << 5 | more}; }
inline constexpr Arg kIndex{6, 1};

// The second and third source: their bits of the high word and of the low one
inline Code second(Arg a) { return {a.bank >= 4 ? 1u << 17 : 0, (a.bank == 4 ? 2 : a.bank == 5 ? 0 : a.bank) << 30 | a.n << 7}; }
inline Code third(Arg a) { return {a.bank >= 4 ? 1u << 16 : 0, (a.bank == 4 ? 2 : a.bank == 5 ? 0 : a.bank) << 28 | (a.n & 127)}; }
inline Code target(Arg a) { return {a.bank == 3 ? 1u << 19 : a.bank == 6 ? 1u << 19 | 2 : a.bank == 5 ? 3 : a.bank, a.n << 21}; }
inline Code first(Arg a) { return {(a.bank == 3 ? 1u << 18 : 0) | (a.bank >= 2 ? 4u : 0), a.n << 14}; }  // of a memory address
inline Code first_short(Arg a) { return {a.bank == 2 ? 4u : 0, a.n << 14}; }                              // of a sum
inline Code join(std::initializer_list<Code> parts) {
    Code out{};
    for (const Code& p : parts)
        out[0] |= p[0], out[1] |= p[1];
    return out;
}
inline Code group(unsigned n, unsigned when = 0) { return {n << 27 | when << 24, 0}; }  // when: 1 to 4 a predicate, 5 and 6 the first two, not

inline constexpr unsigned kAnd = 0x50, kOr = 0x51, kXor = 0x58, kLeft = 0x60, kRight = 0x68;  // group, and which of its two
inline Code bits(unsigned what, Arg to, Arg a, Arg b, unsigned when = 0) {
    Code more = third(b);
    if (b.bank == 4)
        more[1] |= (b.n >> 7 & 127) << 14, more[0] |= (b.n >> 14 & 3) << 4;
    return join({group(what >> 3, when), {(what & 1) << 3, 0}, target(to), second(a), more});
}
// a number with all others of its bits
inline Code clear(Arg to, Arg a, std::uint32_t n) { return join({bits(kAnd, to, a, num(n)), {1u << 11, 0}}); }
inline Code number(Arg to, std::uint32_t v, unsigned when = 0) {
    return join({{0xFC20'0000 | when << 9 | (v >> 21 & 31) << 4 | (v >> 26) << 12, v & 0x1F'FFFF}, target(to)});
}
// The lower halves of a and b multiplied, and c; with a sign, which small numbers have too
inline Code product(Arg to, Arg a, Arg b, Arg c) { return join({group(0x15), {1u << 7, 0}, target(to), first_short(a), second(b), third(c)}); }
inline Code with_sign(Code product) { return join({product, {1u << 11, 0}}); }
inline constexpr unsigned kIsZero = 1u << 8, kIsNot = 2u << 8, kBelow = 1u << 10, kNotBelow = 2u << 10;
inline constexpr std::uint32_t kTestAnd = 3u << 18, kTestXor = 3u << 18 | 2u << 14, kTestLeft = 3u << 18 | 3u << 14, kTestLess = 1u << 18 | 7u << 14;
inline Code test(unsigned predicate, std::uint32_t what, Arg a, Arg b, unsigned is, unsigned when = 0) {
    return join({group(9, when), {1u << 7 | is | predicate << 2, what}, second(a), third(b)});
}
inline Code test_and_keep(unsigned predicate, std::uint32_t what, Arg to, Arg a, Arg b, unsigned is) { return join({test(predicate, what, a, b, is), {0, 1u << 20}, target(to)}); }
inline Code jump(unsigned to, unsigned when = 0) { return {0xF800'0000 | when << 24, to}; }
inline Code hop(int by, unsigned when = 0) { return {0xF800'0040 | when << 24, static_cast<std::uint32_t>(by) & 0xF'FFFF}; }
inline Code call(unsigned to) { return {0xF800'0200, to}; }
inline constexpr Code kReturn{0xF800'0080, 0}, kNop{0xF800'0140, 0}, kSteps{0xFA10'0000, 1}, kSupervisor{0xFAC8'0000, 0};
inline Code link_to(Arg to) { return join({{0xF800'0100, 0}, target(to)}); }
inline Code link_from(Arg from) { return join({{0xF800'00C0, 0}, second(from)}); }
inline Code go_on(unsigned at) { return {0xFA4C'2000, at}; }
inline constexpr unsigned kOne = 1u << 21, kNext = 1u << 9;  // of loads and stores: one word; its address moves on
inline Code load(Arg to, Arg base, unsigned more, unsigned count, unsigned how, unsigned when = 0) {
    return join({group(0x1D, when), {how | (count - 1) << 12 | (to.bank == 2 ? 1u << 7 : 0), to.n << 21}, first(base), second(num(more)), third(num(0))});
}
inline Code store(Arg base, unsigned more, Arg what, unsigned count, unsigned how) {
    return join({group(0x1E), {how | (count - 1) << 12, 0}, first(base), second(num(more)), third(what)});
}
// The place of a word: how many times (lower half) how much (upper half) from there
inline Code store_by(Arg base, Arg place, Arg what) { return join({group(0x1E), {kOne, 0}, first(base), second(place), third(what)}); }
// counter: which of the two that count what is awaited
inline Code get(Arg to, unsigned at, unsigned counter = 0) { return {0xFE21'0000 | counter, 2u << 28 | (at >> 2 & 127) | (at >> 9) << 14 | to.n << 21}; }
inline Code set(unsigned at, Arg what) { return join({{0xFE29'0000, 2u << 28 | (at >> 2 & 127) | (at >> 9) << 14}, second(what)}); }
inline Code set_by(Arg place, Arg what) { return join({{0xFE28'0000, 0}, second(what), third(place)}); }
inline Code lock(unsigned n) { return {0xFD20'0000, n << 4}; }
inline Code release(unsigned n) { return {0xFD20'0000, n << 4 | 1}; }
inline Code emit(unsigned size, unsigned program, unsigned events, unsigned pipe, bool shared) {
    return {0xFB20'B008 | (pipe ? 0x40'0000u : 0x100u) | (shared ? 0x80u : 0), 0x00C0'0000 | size / 2 << 14 | program / 2 << 7 | events / 2};
}
inline const Code kDone = join({bits(kOr, r(0), r(0), num(0)), {1u << 18, 0}});

}  // namespace event_code
