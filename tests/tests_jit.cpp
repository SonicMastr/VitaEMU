// The writer of host code and the memory that the code runs from. The translators themselves are
// compared with their interpreters where those are tested.
#include <bit>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

#include "cpu/jit/code_memory.h"
#include "cpu/jit/x64_emitter.h"
#include "test_util.h"

namespace vitaemu {

using namespace x64;

namespace {

struct Host {
    alignas(16) std::uint64_t data[8] = {};  // as an instruction such as paddb wants its operand in memory
    CodeMemory memory{1 << 20};
    std::uint8_t* at = memory.begin();

    // Runs what `body` writes: with rbx at `data`; the result is eax and r15d as they are at its end.
    template <class F>
    CodeMemory::Out run(std::uint64_t left, const F& body) {
        {
            Emitter e(at, memory.end());
            body(e);
            e.jump_to(memory.leave());
        }
        return memory.enter(data, left, at);
    }
};

void needs_host() {
    if (!CodeMemory::possible())
        throw TestSkip("translated code cannot run here");
}

constexpr Reg kFree[] = {rax, rcx, rdx, rsi, rdi, rbp, r8, r9, r10, r11, r12, r13, r14};

// Every arithmetic form with every pair of registers, compared with the same in C++.
TEST(jit_arithmetic) {
    needs_host();
    Host h;
    std::mt19937_64 random(1);
    const auto two = [&](Reg a, Reg b, std::uint64_t x, std::uint64_t y, auto&& body) {
        h.data[0] = x;
        h.data[1] = y;
        h.run(0, [&](Emitter& e) {
            e.load64(a, Mem{rbx, 0});
            e.load64(b, Mem{rbx, 8});
            body(e);
            e.store64(Mem{rbx, 16}, a);
        });
        return h.data[2];
    };
    for (Reg a : kFree) {
        for (Reg b : kFree) {
            if (a == b)
                continue;
            const std::uint64_t x = random();
            const std::uint64_t y = random();
            const auto x32 = static_cast<std::uint32_t>(x);
            const auto y32 = static_cast<std::uint32_t>(y);
            CHECK(two(a, b, x, y, [&](Emitter& e) { e.alu(Alu::Add, a, b); }) == static_cast<std::uint32_t>(x32 + y32));
            CHECK(two(a, b, x, y, [&](Emitter& e) { e.alu64(Alu::Sub, a, b); }) == x - y);
            CHECK(two(a, b, x, y, [&](Emitter& e) {
                      e.alu(Alu::Xor, a, 0x1234567);
                      e.alu(Alu::And, a, 0x7F);
                  }) == ((x32 ^ 0x1234567) & 0x7F));
            CHECK(two(a, b, x, y, [&](Emitter& e) { e.alu64(Alu::Or, a, -8); }) == (x | ~std::uint64_t{7}));
            CHECK(two(a, b, x, y, [&](Emitter& e) { e.mov(a, b); }) == y32);
            CHECK(two(a, b, x, y, [&](Emitter& e) { e.mov64(a, b); }) == y);
            CHECK(two(a, b, x, y, [&](Emitter& e) { e.mov64(a, y); }) == y);
            CHECK(two(a, b, x, y, [&](Emitter& e) { e.mov(a, y32); }) == y32);
            CHECK(two(a, b, x, y, [&](Emitter& e) { e.sign8(a, b); }) ==
                  static_cast<std::uint32_t>(static_cast<std::int8_t>(y)));
            CHECK(two(a, b, x, y, [&](Emitter& e) { e.zero8(a, b); }) == (y & 0xFF));
            CHECK(two(a, b, x, y, [&](Emitter& e) { e.sign16(a, b); }) ==
                  static_cast<std::uint32_t>(static_cast<std::int16_t>(y)));
            CHECK(two(a, b, x, y, [&](Emitter& e) { e.zero16(a, b); }) == (y & 0xFFFF));
            CHECK(two(a, b, x, y, [&](Emitter& e) { e.sign32(a, b); }) ==
                  static_cast<std::uint64_t>(std::int64_t{static_cast<std::int32_t>(y)}));
            CHECK(two(a, b, x, y, [&](Emitter& e) { e.imul(a, b); }) == static_cast<std::uint32_t>(x32 * y32));
            CHECK(two(a, b, x, y, [&](Emitter& e) { e.imul64(a, b); }) == x * y);
            CHECK(two(a, b, x, y, [&](Emitter& e) { e.neg(a); }) == static_cast<std::uint32_t>(0 - x32));
            CHECK(two(a, b, x, y, [&](Emitter& e) { e.neg64(a); }) == 0 - x);
            CHECK((two(a, b, x, y, [&](Emitter& e) { e.alu8(Alu::Sub, a, b); }) & 0xFF) == ((x - y) & 0xFF));
            CHECK((two(a, b, x, y, [&](Emitter& e) { e.alu8(Alu::Xor, a, 0xA5u); }) & 0xFF) == ((x ^ 0xA5) & 0xFF));
            CHECK((two(a, b, x, y, [&](Emitter& e) { e.alu16(Alu::Add, a, b); }) & 0xFFFF) == ((x + y) & 0xFFFF));
            CHECK((two(a, b, x, y,
                       [&](Emitter& e) {
                           e.bit_test(b, 13);
                           e.alu8(Alu::Adc, a, 0u);
                       }) &
                   0xFF) == ((x + (y >> 13 & 1)) & 0xFF));
            if (a == rax) {  // sign, zero, half carry, parity, carry
                const unsigned d = (x - y) & 0xFF;
                const unsigned f = (d & 0x80) | (d ? 0 : 0x40) | ((x ^ y ^ d) & 0x10) | (std::popcount(d) & 1 ? 0 : 4) |
                                   2 | ((x & 0xFF) < (y & 0xFF));
                CHECK(two(a, b, x, y, [&](Emitter& e) {
                          e.alu8(Alu::Sub, a, b);
                          e.flags_into_eax();
                      }) == f);
            }
            CHECK(two(a, b, x, y, [&](Emitter& e) { e.invert(a); }) == static_cast<std::uint32_t>(~x32));
            CHECK(two(a, b, x, y, [&](Emitter& e) { e.shift(Shift::Sar, a, 5); }) ==
                  static_cast<std::uint32_t>(static_cast<std::int32_t>(x32) >> 5));
            CHECK(two(a, b, x, y, [&](Emitter& e) { e.shift64(Shift::Shr, a, 33); }) == x >> 33);
            CHECK(two(a, b, x, y, [&](Emitter& e) { e.highest_bit(a, b); }) == (y32 ? 31u - std::countl_zero(y32) : x));
            CHECK(two(a, b, x, y, [&](Emitter& e) { e.lea(a, Mem{a, 100, b, 2}); }) ==
                  static_cast<std::uint32_t>(x32 + 100 + 4 * y32));
            CHECK(two(a, b, x, y, [&](Emitter& e) { e.lea64(a, Mem{b, -3}); }) == y - 3);
            CHECK(two(a, b, x, y, [&](Emitter& e) { e.swap(a, b); }) == y32);
            if (a != rcx && b != rcx) {
                CHECK(two(a, b, x, y, [&](Emitter& e) {
                          e.mov(rcx, b);
                          e.shift_cl(Shift::Shl, a);
                      }) == static_cast<std::uint32_t>(x32 << (y32 & 31)));
            }
            for (const auto& [c, holds] :
                 {std::pair{If::Below, x32 < y32},
                  {If::Above, x32 > y32},
                  {If::Equal, x32 == y32},
                  {If::Less, static_cast<std::int32_t>(x32) < static_cast<std::int32_t>(y32)},
                  {If::NotLess, static_cast<std::int32_t>(x32) >= static_cast<std::int32_t>(y32)}}) {
                CHECK(two(a, b, x, y, [&, c = c](Emitter& e) {
                          e.alu(Alu::Cmp, a, b);
                          e.set(c, a);
                          e.zero8(a, a);
                      }) == (holds ? 1u : 0u));
                CHECK(two(a, b, x, y, [&, c = c](Emitter& e) {
                          e.alu(Alu::Cmp, a, b);
                          e.move_if(c, a, b);
                      }) == (holds ? y32 : x32));
                CHECK(two(a, b, x, y, [&, c = c](Emitter& e) {
                          Emitter::Label on;
                          e.alu(Alu::Cmp, a, b);
                          e.keep(a, 1);
                          e.jump(c, on);
                          e.mov(a, 0u);
                          e.bind(on);
                      }) == (holds ? 1u : 0u));
            }
        }
    }
    h.data[0] = 1'000'000'007;
    h.data[1] = 1234;
    const auto r = h.run(5, [&](Emitter& e) {
        e.load(rax, Mem{rbx, 0});
        e.load(rsi, Mem{rbx, 8});
        e.neg(rax);
        e.sign_into_edx();
        e.divide_signed(rsi);
        e.store(Mem{rbx, 16}, rdx);
    });
    CHECK(static_cast<std::int32_t>(r.why) == -1'000'000'007 / 1234 &&
          static_cast<std::int32_t>(h.data[2]) == -1'000'000'007 % 1234 && r.left == 5);
}

// Loads and stores of every size through every register, with and without a distance and an index.
TEST(jit_memory) {
    needs_host();
    Host h;
    std::uint8_t bytes[512];
    for (unsigned n = 0; n < sizeof bytes; n++)
        bytes[n] = static_cast<std::uint8_t>(n * 37 + 11);
    for (Reg base : kFree) {
        for (Reg to : kFree) {
            for (std::int32_t disp : {0, 8, 200, -16}) {
                const Reg index = base == r12 || to == r12 ? rsi : r12;
                if (index == base || index == to)
                    continue;
                h.data[0] = reinterpret_cast<std::uint64_t>(bytes + 64);
                const auto get = [&](auto&& body) {
                    h.run(0, [&](Emitter& e) {
                        e.load64(base, Mem{rbx, 0});
                        e.mov(index, 5);
                        body(e);
                        e.store64(Mem{rbx, 16}, to);
                    });
                    return h.data[2];
                };
                const auto there = [&]<class T>(T, std::int32_t at) {
                    T v;
                    std::memcpy(&v, bytes + 64 + at, sizeof v);
                    return v;
                };
                CHECK(get([&](Emitter& e) { e.load8(to, Mem{base, disp}); }) == there(std::uint8_t{}, disp));
                CHECK(get([&](Emitter& e) { e.load8s(to, Mem{base, disp}); }) ==
                      static_cast<std::uint32_t>(there(std::int8_t{}, disp)));
                CHECK(get([&](Emitter& e) { e.load16(to, Mem{base, disp}); }) == there(std::uint16_t{}, disp));
                CHECK(get([&](Emitter& e) { e.load16s(to, Mem{base, disp}); }) ==
                      static_cast<std::uint32_t>(there(std::int16_t{}, disp)));
                CHECK(get([&](Emitter& e) { e.load(to, Mem{base, disp, index, 2}); }) ==
                      there(std::uint32_t{}, disp + 20));
                CHECK(get([&](Emitter& e) { e.load64(to, Mem{base, disp}); }) == there(std::uint64_t{}, disp));
                if (to == base)
                    continue;
                std::uint8_t before[512];
                std::uint8_t wanted[512];
                std::memcpy(before, bytes, sizeof bytes);
                const std::uint64_t v = 0x8877665544332211;
                for (unsigned size : {1u, 2u, 4u, 8u}) {
                    std::memcpy(wanted, before, sizeof bytes);
                    std::memcpy(wanted + 64 + disp, &v, size);
                    h.run(0, [&](Emitter& e) {
                        e.load64(base, Mem{rbx, 0});
                        e.mov64(to, v);
                        const Mem m{base, disp};
                        switch (size) {
                        case 1: e.store8(m, to); break;
                        case 2: e.store16(m, to); break;
                        case 4: e.store(m, to); break;
                        default: e.store64(m, to);
                        }
                    });
                    CHECK(std::memcmp(bytes, wanted, sizeof bytes) == 0);
                    std::memcpy(bytes, before, sizeof bytes);
                }
            }
        }
    }
    h.run(0, [&](Emitter& e) {
        e.store(Mem{rbx, 24}, 0x12345678u);
        e.store8(Mem{rbx, 28}, 0x9A);
        e.alu(Alu::Add, Mem{rbx, 24}, 1u);
        e.mov(rdx, 0x100);
        e.alu(Alu::Xor, Mem{rbx, 24}, rdx);
    });
    CHECK(h.data[3] == 0x9A'12345779);
}

// The vector registers, all sixteen: those above 5 are the caller's and come back as they were.
TEST(jit_vectors) {
    needs_host();
    Host h;
    h.data[0] = 0x0102030405060708;
    h.data[1] = 0x1020304050607080;
    for (unsigned a = 0; a < 16; a++) {
        for (unsigned b = 0; b < 16; b++) {
            if (a == b)
                continue;
            const Xmm x = static_cast<Xmm>(a);
            const Xmm y = static_cast<Xmm>(b);
            h.run(0, [&](Emitter& e) {
                e.load64(x, Mem{rbx, 0});
                e.load64(y, Mem{rbx, 8});
                e.vector(0x66, 0x0FFC, x, y);  // paddb
                e.store64(Mem{rbx, 16}, x);
                e.vector_shift(0x73, 2, x, 8);  // psrlq
                e.mov64(rcx, x);
                e.store64(Mem{rbx, 24}, rcx);
                e.vector(0x66, 0x0F3800, y, y);  // pshufb: y is not needed any more
                e.mov64(x, rcx);
                e.vector(0x66, 0x0FFC, x, Mem{rbx, 0});
                e.store64(Mem{rbx, 32}, x);
            });
            CHECK(h.data[2] == 0x1122334455667788 && h.data[3] == 0x0011223344556677 && h.data[4] == 0x1132537495b6d7f);
        }
    }
}

#if !defined(__aarch64__) && !defined(_M_ARM64)
// The instructions for 512 bits, as an assembler writes them: not every processor runs them.
TEST(jit_widest) {
    using Wide = Emitter::Wide;
    constexpr Wide kAdd{0x66, 0x0FFE};              // vpaddd
    constexpr Wide kShift{0x66, 0x0F72};            // vpsrld with digit 2
    constexpr Wide kPermute{0x66, 0x0F3A00, true};  // vpermq
    const auto writes = [](const std::vector<std::uint8_t>& want, auto&& body) {
        std::vector<std::uint8_t> room(16);
        Emitter e(room.data(), room.data() + room.size());
        body(e);
        room.resize(static_cast<std::size_t>(e.here() - room.data()));
        return room == want;
    };
    CHECK(writes({0x62, 0x41, 0x75, 0x40, 0xFE, 0xF1}, [&](Emitter& e) { e.widest(kAdd, 30, 17, 9); }));
    CHECK(writes({0x62, 0xB2, 0x5D, 0x4A, 0x64, 0xDD}, [](Emitter& e) { e.widest({0x66, 0x0F3864}, 3, 4, 21, 2); }));
    CHECK(writes({0x62, 0xD1, 0x4D, 0x40, 0x72, 0xD5}, [&](Emitter& e) { e.widest(kShift, 2, 22, 13); }));
    CHECK(writes({0x62, 0x23, 0xFD, 0x48, 0x00, 0xFC}, [&](Emitter& e) { e.widest(kPermute, 31, 0, 20); }));
    // A short displacement counts in 64 bytes, and there is none for what is between.
    CHECK(writes({0x62, 0xF1, 0x6D, 0x48, 0xFE, 0x4C, 0x33, 0x01},
                 [&](Emitter& e) { e.widest(kAdd, 1, 2, Mem{rbx, 64, rsi}); }));
    CHECK(writes({0x62, 0xF1, 0x6D, 0x48, 0xFE, 0x8C, 0x33, 0x41, 0, 0, 0},
                 [&](Emitter& e) { e.widest(kAdd, 1, 2, Mem{rbx, 65, rsi}); }));
    CHECK(
        writes({0x62, 0x51, 0x3D, 0x40, 0xFE, 0x46, 0x7F}, [&](Emitter& e) { e.widest(kAdd, 8, 24, Mem{r14, 8128}); }));
    CHECK(writes({0x62, 0x51, 0x3D, 0x40, 0xFE, 0x86, 0, 0x20, 0, 0},
                 [&](Emitter& e) { e.widest(kAdd, 8, 24, Mem{r14, 8192}); }));
    CHECK(writes({0x62, 0x51, 0x3D, 0x40, 0xFE, 0x46, 0x80},
                 [&](Emitter& e) { e.widest(kAdd, 8, 24, Mem{r14, -8192}); }));
    CHECK(writes({0x62, 0xA2, 0x7D, 0x41, 0x90, 0x1C, 0xA0}, [](Emitter& e) { e.gather_widest(19, rax, 28, 1); }));
    CHECK(writes({0x62, 0xB2, 0x7D, 0x49, 0x90, 0x14, 0x98}, [](Emitter& e) { e.gather_widest(2, rax, 11, 1); }));
}

#endif

// Translated code calls functions of the program, and an exception from one goes through it.
struct Thrown {};
std::uint32_t sums(std::uint32_t* p, std::uint32_t a, std::uint32_t b, std::uint32_t c) {
    return *p = a + 10 * b + 100 * c;
}
void throws_it() { throw Thrown{}; }
TEST(jit_calls) {
    needs_host();
    Host h;
    const auto r = h.run(77, [&](Emitter& e) {
        e.mov64(rcx, rbx);
        e.mov(rdx, 1);
        e.mov(r8, 2);
        e.mov(r9, 3);
        e.call(reinterpret_cast<const void*>(&sums));
    });
    CHECK(r.why == 321 && r.left == 77 && h.data[0] == 321);
    double kept = 1.5;
    for (int n = 0; n < 3; n++) {
        kept *= 2;
        CHECK(throws<Thrown>([&] {
            h.run(0, [&](Emitter& e) {
                e.mov(r12, 5);
                e.call(reinterpret_cast<const void*>(&throws_it));
            });
        }));
    }
    CHECK(kept == 12);
}

// Too little room is an error, not a write past the end.
TEST(jit_room) {
    std::uint8_t few[8];
    Emitter e(few, few + sizeof few);
    CHECK(throws<Emitter::OutOfRoom>([&] {
        for (int n = 0; n < 9; n++)
            e.byte(0x90);
    }));
    CHECK(e.here() == few + 8);
}

}  // namespace

}  // namespace vitaemu
