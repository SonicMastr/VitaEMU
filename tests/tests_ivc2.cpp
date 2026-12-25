// The vector unit of Venezia's cores and the bundles that use it (docs/hardware/ivc2.md).
// Expected values are worked out by hand from the description of each operation.
#include <cmath>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "core/bus.h"
#include "core/diagnostics.h"
#include "cpu/mep/ivc2.h"
#include "cpu/mep/mep.h"
#include "mep_asm.h"
#include "test_util.h"

using namespace vitaemu;
using namespace vitaemu::mepasm;

namespace {

using Slot = Ivc2::Slot;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

// The 28-bit form: [immediate][operation][q][p][o].
constexpr u32 op28(unsigned imm, unsigned op, unsigned q, unsigned p, unsigned o) {
    return imm << 20 | op << 15 | q << 10 | p << 5 | o;
}

struct Unit : Ivc2 {
    u32 gpr[16] = {};
    bool knows(Slot slot, u32 insn) const {
        Writes w;
        return work_out(slot, insn, gpr, w);
    }
    void go(Slot slot, u32 insn) {
        Writes w;
        CHECK(work_out(slot, insn, gpr, w));
        commit(w, gpr);
    }
    // o = f(q, p), in the second slot, which has nearly every operation.
    u64 of(unsigned imm, unsigned op, u64 q, u64 p, unsigned p_field = 2) {
        reg[1] = q;
        reg[2] = p;
        go(Slot::P1, op28(imm, op, 1, p_field, 3));
        return reg[3];
    }
    u64 of1(unsigned which, u64 q) { return of(0, 0x10, q, 0, which); }
    u64 with(unsigned which, u64 q, unsigned imm) { return of(imm, 0x15, q, 0, which); }
    // q and p into accumulator set 1, or set 0 from the first slot.
    void acc(unsigned imm, unsigned op, unsigned o, u64 q, u64 p, Slot slot = Slot::P1) {
        reg[1] = q;
        reg[2] = p;
        go(slot, op28(imm, op, 1, 2, o));
    }
    u64 get(unsigned which, Slot slot = Slot::P1) {
        go(slot, op28(0, 0x19, 0, which, 3));
        return reg[3];
    }
    bool set1_is(std::initializer_list<u32> v) const {
        unsigned i = kAcc1;
        for (u32 x : v)
            if (control[i++] != x)
                return false;
        return true;
    }
    bool set0_is(std::initializer_list<u32> v) const {
        unsigned i = kAcc0;
        for (u32 x : v)
            if (control[i++] != x)
                return false;
        return true;
    }
};

void ivc2_elements() {
    Unit u;
    // sums, differences: each element wraps by itself
    CHECK(u.of(0, 0x01, 0x01FF'7F80'0000'0010, 0x0101'0180'0000'00F8) == 0x0200'8000'0000'0008);
    CHECK(u.of(0, 0x02, 0xFFFF'7FFF'0001'0002, 0x0001'0001'0001'FFFF) == 0x0000'8000'0002'0001);
    CHECK(u.of(0, 0x03, 0xFFFFFFFF'00000001, 0x00000001'00000002) == 0x00000000'00000003);
    CHECK(u.of(0x03, 0x14, 0x00000000'FFFFFFFF, 1) == 0x00000001'00000000);
    CHECK(u.of(0x05, 0x14, 0x0000'0005'0000'0001, 0x0001'0002'0000'0002) == 0xFFFF'0003'0000'FFFF);
    // limited, with the element's flags in the slot's own register
    CHECK(u.control[Ivc2::kCofr1] == 0);
    CHECK(u.of(0x0A, 0x14, 0x7FFF'8000'0001'0002, 0x0001'FFFF'0001'0001) == 0x7FFF'8000'0002'0003);
    CHECK(u.control[Ivc2::kCofr1] == 0xF0 && u.control[Ivc2::kCofr0] == 0);
    CHECK(u.of(0x0F, 0x14, 0x80000000'00000005, 0x00000001'00000007) == 0x80000000'FFFFFFFE);
    CHECK(u.of(0x5C, 0x14, 0x40000000'00000001, 1) == 0x7FFFFFFF'00000002);
    // widened sums and differences, upper and lower halves
    CHECK(u.of(0x10, 0x14, 0xFF01'0203'0000'0000, 0x0101'01FF'0000'0000) == 0x0100'0002'0003'0102);
    CHECK(u.of(0x17, 0x14, 0xFF01'0280, 0x0101'0201) == 0xFFFE'0000'0000'FF7F);
    // averages with and without rounding, distances
    CHECK(u.of(0x18, 0x14, 0xFF00'0000'0000'0001, 0xFF01'0000'0000'0002) == 0xFF01'0000'0000'0002);
    CHECK(u.of(0x1C, 0x14, 0xFF00'0000'0000'0001, 0xFF01'0000'0000'0002) == 0xFF00'0000'0000'0001);
    CHECK(u.of(0x20, 0x14, 0x00FF'0000'0000'0005, 0xFF00'0000'0000'0007) == 0xFFFF'0000'0000'0002);
    CHECK(u.of(0x22, 0x14, 0x0001'FFFF'0000'0005, 0xFFFF'0001'0000'0007) == 0x0002'0002'0000'0002);
    // logic
    CHECK(u.of(0x24, 0x14, 0xF0F0, 0xFF00) == 0xF000 && u.of(0x25, 0x14, 0xF0F0, 0xFF00) == 0xFFF0);
    CHECK(u.of(0x26, 0x14, 0xF0F0, 0xFF00) == ~u64{0xFFF0} && u.of(0x27, 0x14, 0xF0F0, 0xFF00) == 0x0FF0);
    // largest and smallest, with and without a sign
    CHECK(u.of(0x30, 0x14, 0x80FF, 0x7F01) == 0x80FF && u.of(0x31, 0x14, 0x80FF, 0x7F01) == 0x7F01);
    CHECK(u.of(0x3B, 0x14, 0x8000'0005, 0x0001'0003) == 0x8000'0003 && u.of(0x3C, 0x14, 0x80000000, 1) == 1);
    // interleaving takes p's element first
    CHECK(u.of(0, 0x05, 0x1716151413121110, 0x0706050403020100) == 0x1707160615051404);
    CHECK(u.of(0, 0x09, 0x1716151413121110, 0x0706050403020100) == 0x1303120211011000);
    CHECK(u.of(0, 0x06, 0x1716151413121110, 0x0706050403020100) == 0x1716070615140504);
    CHECK(u.of(0, 0x0B, 0x1716151413121110, 0x0706050403020100) == 0x1312111003020100);
    // narrowing: q above, p below, limited
    CHECK(u.of(0x2C, 0x14, 0x0100'FFFF'0080'0001, 0x0002'0003'0004'0005) == 0xFF00'8001'0203'0405);
    CHECK(u.of(0x2D, 0x14, 0x0100'FF00'0080'0001, 0) == 0x7F80'7F01'0000'0000);
    CHECK(u.of(0x2F, 0x14, 0x00010000'FFFF0000, 0x00000001'FFFFFFFF) == 0x7FFF'8000'0001'FFFF);
    // q moved up, filled from the top of p
    CHECK(u.of(3, 0x08, 0x1716151413121110, 0x0706050403020100) == 0x1413121110070605);
    CHECK(u.of(0, 0x08, 0x1716151413121110, 0x0706050403020100) == 0x1716151413121110);
    u.control[Ivc2::kCsar0] = 1;
    u.control[Ivc2::kCsar1] = 7;
    CHECK(u.of(0, 0x0C, 0x1716151413121110, 0x0706050403020100) == 0x1615141312111007);
    CHECK(u.of(0, 0x0D, 0x1716151413121110, 0x0706050403020100) == 0x1007060504030201);
    // one operand
    CHECK(u.of1(0x00, 77) == 77 && u.of1(0x02, 0xFFFF'8000'0003'0000) == 0x0001'8000'0003'0000);
    CHECK(u.of1(0x04, 0x0001'8000'0000'00FF) == 0x000F'0000'0010'0008);
    CHECK(u.of1(0x07, 0xFFFFFFFF'00000001) == 0x0000001F'0000001E);
    CHECK(u.of1(0x08, 0x0000'0000'FF01'0203) == 0x0100'0005 && u.of1(0x0B, 0x00000002'FFFFFFFF) == 1);
    CHECK(u.of1(0x0D, 0x12) == 0x1212121212121212 && u.of1(0x0E, 0x1234) == 0x1234'1234'1234'1234);
    CHECK(u.of1(0x11, 0x80'7F'01'FF'00000000) == 0xFF80'007F'0001'FFFF);
    CHECK(u.of1(0x17, 0x1234'5678'8000'0001) == 0xFFFF8000'00000001);
    CHECK(u.of1(0x1B, 0x80000000) == 0xFFFFFFFF'80000000 && u.of1(0x1F, 0x0001'8000'0002'0003) == 0xFFFF8000'00000003);
    // shifts by a register, by a register for each element, by an immediate
    CHECK(u.of(0x42, 0x14, 0x8000'0010'0000'0001, 4) == 0x0800'0001'0000'0000);
    CHECK(u.of(0x4A, 0x14, 0x8000'0010'0000'0001, 4) == 0xF800'0001'0000'0000);
    CHECK(u.of(0x43, 0x14, 0x8000'8000'8000'8000, 0x0000'0001'0002'0003) == 0x8000'4000'2000'1000);
    CHECK(u.of(0x56, 0x14, 0x1, 63) == 0x80000000'00000000);
    CHECK(u.with(0x01, 0x8000'0100'0000'0000, 8) == 0x0080'0001'0000'0000);
    CHECK(u.with(0x06, 0x80000000'00000010, 4) == 0xF8000000'00000001 && u.with(0x0B, 1, 40) == u64{1} << 40);
    CHECK(u.with(0x0D, 0x4000'C000'0001'0000, 1) == 0x7FFF'8000'0002'0000);
    // clipping to a number of bits
    CHECK(u.with(0x10, 0x00000100'FFFFFFFF, 8) == 0x000000FF'00000000);
    CHECK(u.with(0x11, 0x00000100'FFFFFF00, 8) == 0x0000007F'FFFFFF80 && u.with(0x11, 5, 0) == 0);
    // constants: bytes, halfwords with a sign, words, the register
    u.go(Slot::P1, op28(0, 0x16, 4, 2, 5));
    CHECK(u.reg[4] == 0x4545454545454545);
    u.go(Slot::P1, 0xFFu << 20 | 0x16u << 15 | 4u << 10 | 1u << 8 | 0xFE);
    CHECK(u.reg[4] == 0xFFFE'FFFE'FFFE'FFFE);
    u.go(Slot::P1, 0xFFu << 20 | 0x17u << 15 | 4u << 10 | 1u << 8 | 0xFE);
    CHECK(u.reg[4] == 0xFFFFFFFE'FFFFFFFE);
    u.go(Slot::P1, 0xFFu << 20 | 0x17u << 15 | 4u << 10 | 2u << 8 | 0xFE);
    CHECK(u.reg[4] == 0xFFFE);
}

void ivc2_flags() {
    Unit u;
    const auto cc = [&](unsigned op, unsigned imm, unsigned which, u64 q, u64 p) {
        u.reg[1] = q;
        u.reg[2] = p;
        u.go(Slot::P1, op28(imm, op, 1, 2, which));
        return u.control[Ivc2::kCc];
    };
    CHECK(cc(0x12, 0, 0x01, 0x0102'0304'0506'0708, 0x0102'0004'0506'0700) == 0xDE);  // equal bytes
    CHECK(cc(0x12, 0, 0x03, 0x0102'0304'0506'0708, 0x0102'0004'0506'0700) == 0xCC);  // equal halfwords
    CHECK(cc(0x12, 0, 0x0D, 1, 1) == 0x00);                                          // different words
    CHECK(cc(0x12, 0, 0x10, 0x80, 0x7F) == 0x01 && cc(0x12, 0, 0x11, 0x80, 0x7F) == 0x00);
    CHECK(cc(0x12, 0, 0x1C, 0x80000000'00000001, 0x7FFFFFFF'00000002) == 0xF0);
    CHECK(cc(0x12, 0, 0x00, 0x0101'0101'0101'0100, 0x0001'0101'0101'0101) == 0x7E);  // neither is zero
    // combined with what is there
    u.control[Ivc2::kCc] = 0x0F;
    CHECK(cc(0x13, 0, 0x05, 1, 1) == 0x0F && cc(0x13, 0, 0x05, 1, u64{1} << 32 | 1) == 0x0F);
    CHECK(cc(0x13, 1, 0x05, 2, 1) == 0xFF);
    // choosing between two registers byte by byte
    u.control[Ivc2::kCc] = 0x81;
    CHECK(u.of(0, 0x04, 0x1716151413121110, 0x0706050403020100) == 0x1706050403020110);
    // counting them, in the register itself
    u.reg[1] = 0xFF00'0000'0000'0005;
    u.reg[0] = 77;
    u.go(Slot::P1, op28(0, 0x10, 1, 0x0C, 0));
    CHECK(u.reg[1] == 0x0000'0000'0000'0006 && u.reg[0] == 77);
    CHECK(!u.knows(Slot::P1, op28(0, 0x10, 1, 0x0C, 3)));
    // to and from a register
    u.reg[7] = 0x1FF;
    u.go(Slot::P1, op28(0, 0x11, 7, 0x11, 0));
    CHECK(u.control[Ivc2::kCc] == 0xFF);
    u.go(Slot::P1, op28(0, 0x11, 0, 0x01, 8));
    CHECK(u.reg[8] == 0xFF);
}

void ivc2_shuffles() {
    Unit u;
    u.control[8] = 0x76543210;  // p as it is
    u.control[9] = 0x6543EDCB;  // the upper halves of 64-bit numbers, 24 bits down
    u.control[10] = 0xFEDCBA98;  // q as it is
    u.control[11] = 0x0F0F0F0F;
    const u64 q = 0x1716151413121110, p = 0x0706050403020100;
    CHECK(u.of(0x28, 0x14, q, p) == p && u.of(0x2A, 0x14, q, p) == q);
    CHECK(u.of(0x29, 0x14, q, p) == 0x0605040316151413);
    CHECK(u.of(0x2B, 0x14, q, p) == 0x0017001700170017);
    // Their control registers, set from one of the unit's own registers and read back.
    u.reg[4] = 0x99999999'01234567;
    u.go(Slot::P0Short, op28(0, 0x11, 4, 0x1A, 0));
    u.go(Slot::P1, op28(0, 0x11, 0, 0x0A, 5));
    CHECK(u.control[10] == 0x01234567 && u.reg[5] == 0x01234567 && u.of(0x2A, 0x14, q, p) == 0x0001020304050607);
    CHECK(!u.knows(Slot::P1, op28(0, 0x11, 4, 0x1C, 0)) && !u.knows(Slot::P1, op28(0, 0x11, 0, 0x04, 5)));
}

void ivc2_accumulators() {
    Unit u;
    // Sums of bytes: every accumulator takes one.
    u.acc(0, 0x18, 0x00, 0xFF02030405060708, 0xFF01010101010101);
    CHECK(u.set1_is({9, 8, 7, 6, 5, 4, 3, 0x1FE}));
    u.acc(0, 0x18, 0x05, 0xFF, 0x01);  // signed, added
    CHECK(u.set1_is({9, 8, 7, 6, 5, 4, 3, 0x1FE}));
    u.acc(0, 0x18, 0x0F, 0x0001'0002'0003'0004, 0x0002'0002'0002'0002);  // differences added, lower four
    CHECK(u.set1_is({11, 9, 7, 5, 5, 4, 3, 0x1FE}));
    u.acc(0, 0x18, 0x12, 0x0001'0002'0003'0004, 0x0002'0002'0002'0002);  // distances, upper four
    CHECK(u.set1_is({11, 9, 7, 5, 2, 1, 0, 1}));
    // The first slot has the other set.
    u.acc(0, 0x18, 0x03, 0x0001'0002'0003'0004, 0x0002'0002'0002'0002, Slot::P0Short);
    CHECK(u.set0_is({6, 5, 4, 3}) && u.control[Ivc2::kAcc1] == 11);
    // Loads from registers, and all the ways back.
    u.acc(0, 0x18, 0x1B, 0x7000'FFFF'0001'0100, 0x0004'0003'0002'8000);
    CHECK(u.set1_is({0xFFFF8000, 2, 3, 4, 0x100, 1, 0xFFFFFFFF, 0x7000}));
    CHECK(u.get(0x01) == 0x00FF'0100'0403'0200 && u.get(0x08) == 0xFF00'01FF'0403'0200);
    CHECK(u.get(0x09) == 0x7FFF'017F'0403'0280);
    CHECK(u.get(0x02) == 0x7000'FFFF'0001'0100 && u.get(0x03) == 0x0004'0003'0002'8000);
    CHECK(u.get(0x04) == 0x00007000'FFFFFFFF && u.get(0x05) == 0x00000001'00000100);
    CHECK(u.get(0x06) == 0x00000004'00000003 && u.get(0x07) == 0x00000002'FFFF8000);
    CHECK(u.get(0x0E) == 0x00007000'00000001 && u.get(0x0F) == 0x00000004'00000002);
    u.acc(0, 0x18, 0x1D, 0x00000000'00000007, 0x00000001'00000000);
    CHECK(u.set1_is({0, 1, 7, 0, 0x100, 1, 0xFFFFFFFF, 0x7000}));
    CHECK(u.get(0x0D) == 0x00000007'7FFFFFFF);
    // Limited to a halfword.
    u.control[Ivc2::kAcc1 + 4] = 0x12345;
    u.control[Ivc2::kAcc1 + 5] = 0xFFFE0000;
    CHECK((u.get(0x0A) & 0xFFFFFFFF) == 0x8000'7FFF);
    // Shifts of all eight, by an immediate and by a register.
    for (unsigned i = 0; i < 8; i++)
        u.control[Ivc2::kAcc1 + i] = 0x80000010;
    u.go(Slot::P1, op28(0, 0x19, 0, 0x1D, 4));
    CHECK(u.set1_is({0xF8000001, 0xF8000001, 0xF8000001, 0xF8000001, 0xF8000001, 0xF8000001, 0xF8000001, 0xF8000001}));
    u.reg[1] = 4;
    u.go(Slot::P1, op28(0, 0x19, 1, 0x1A, 0));
    CHECK(u.control[Ivc2::kAcc1] == 0x80000010 && u.control[Ivc2::kAcc1 + 7] == 0x80000010);
    // The two sets: a sum, a copy, an exchange.
    for (unsigned i = 0; i < 8; i++) {
        u.control[Ivc2::kAcc0 + i] = i;
        u.control[Ivc2::kAcc1 + i] = 0x100;
    }
    u.go(Slot::P1, op28(0, 0x19, 0, 0x12, 0));
    CHECK(u.set1_is({0, 1, 2, 3, 4, 5, 6, 7}) && u.set0_is({0x100, 0x100, 0x100, 0x100, 0x100, 0x100, 0x100, 0x100}));
    u.go(Slot::P1, op28(0, 0x19, 0, 0x10, 0));
    CHECK(u.set1_is({0x100, 0x101, 0x102, 0x103, 0x104, 0x105, 0x106, 0x107}));
    u.go(Slot::P0Short, op28(0, 0x19, 0, 0x11, 0));
    CHECK(u.set0_is({0x100, 0x101, 0x102, 0x103, 0x104, 0x105, 0x106, 0x107}));
}

void ivc2_products() {
    Unit u;
    u.acc(0, 0x1E, 0x08, 0xFF00'0000'0000'0002, 0xFF00'0000'0000'0003);
    CHECK(u.set1_is({6, 0, 0, 0, 0, 0, 0, 0xFE01}));
    u.acc(0, 0x1E, 0x11, 0xFF00'0000'0000'0002, 0x0200'0000'0000'00FF);  // signed bytes, added
    CHECK(u.set1_is({4, 0, 0, 0, 0, 0, 0, 0xFDFF}));
    u.acc(0, 0x1E, 0x0B, 0x8000'0001'0002'FFFF, 0x8000'0005'0006'0007);  // halfwords, lower four
    CHECK(u.set1_is({0xFFFFFFF9, 12, 5, 0x40000000, 0, 0, 0, 0xFDFF}));
    u.acc(0, 0x1E, 0x1B, 1, 1);  // subtracted
    CHECK(u.control[Ivc2::kAcc1] == 0xFFFFFFF8);
    u.acc(0, 0x1E, 0x00, 0x05, 0x07);  // squares of differences
    CHECK(u.control[Ivc2::kAcc1] == 4 && u.control[Ivc2::kAcc1 + 7] == 0);
    // doubled fractions, limited
    u.acc(2, 0x1E, 0x0B, 0x8000'4000'0001'0000, 0x8000'4000'0001'0000);
    CHECK(u.set1_is({0, 2, 0x20000000, 0x7FFFFFFF}));
    // words: 64-bit products in pairs
    u.acc(0, 0x1E, 0x0F, 0xFFFFFFFF'80000000, 0x00000002'80000000);
    CHECK(u.set1_is({0, 0x40000000, 0xFFFFFFFE, 0xFFFFFFFF}));
    u.acc(0, 0x1E, 0x0C, 0xFFFFFFFF'00000003, 0xFFFFFFFF'00000005);  // no sign, the upper four
    CHECK(u.control[Ivc2::kAcc1 + 4] == 15 && u.control[Ivc2::kAcc1 + 6] == 1 && u.control[Ivc2::kAcc1 + 7] == 0xFFFFFFFE);
    u.acc(0, 0x1E, 0x17, 1, 0xFFFFFFFF);
    CHECK(u.control[Ivc2::kAcc1] == 0xFFFFFFFF && u.control[Ivc2::kAcc1 + 1] == 0x3FFFFFFF);
    u.acc(0, 0x1E, 0x1F, 1, 0xFFFFFFFF);
    CHECK(u.control[Ivc2::kAcc1] == 0 && u.control[Ivc2::kAcc1 + 1] == 0x40000000);
    u.acc(2, 0x1E, 0x0F, 0x80000000'40000000, 0x80000000'40000000);
    CHECK(u.set1_is({0, 0x20000000, 0xFFFFFFFF, 0x7FFFFFFF}) && (u.control[Ivc2::kCofa1] & 0xF) == 0xC);
    u.acc(3, 0x1E, 0x17, 0x7FFFFFFF'40000000, 0x7FFFFFFF'40000000);
    CHECK(u.set1_is({0, 0x40000000, 0xFFFFFFFF, 0x7FFFFFFF}));
    u.control[Ivc2::kCofa1] = 0;
    u.acc(3, 0x1E, 0x1F, 0x80000000'40000000, 0x7FFFFFFF'40000000);  // taken away: limited above
    CHECK(u.set1_is({0, 0x20000000, 0xFFFFFFFF, 0x7FFFFFFF}) && (u.control[Ivc2::kCofa1] & 0xFF) == 0xC);
    for (int i = 0; i < 2; i++)
        u.acc(3, 0x1E, 0x1E, 0x7FFFFFFF'00000001, 0x7FFFFFFF'00000001);  // the upper four, down to the lowest
    CHECK(u.control[Ivc2::kAcc1 + 4] == 11 && u.control[Ivc2::kAcc1 + 5] == 0);
    CHECK(u.control[Ivc2::kAcc1 + 6] == 0 && u.control[Ivc2::kAcc1 + 7] == 0x80000000);
    // the same without doubling
    u.acc(0, 0x1E, 0x0F, 3, 0x40000000);
    u.acc(1, 0x1E, 0x17, 0x80000000'00000001, 0x80000000'FFFFFFFF);
    u.acc(1, 0x1E, 0x17, 0x80000000'00000001, 0x80000000'FFFFFFFF);
    CHECK(u.set1_is({0xBFFFFFFE, 0, 0xFFFFFFFF, 0x7FFFFFFF}));
    u.acc(1, 0x1E, 0x1F, 0x80000000'00000001, 0x80000000'FFFFFFFF);
    CHECK(u.set1_is({0xBFFFFFFF, 0, 0xFFFFFFFF, 0x3FFFFFFF}));
    // and halfwords, doubled and limited to 32 bits
    u.acc(2, 0x1E, 0x0B, 0x4000'8000'0001'0002, 0x4000'8000'0001'0003);
    CHECK(u.set1_is({12, 2, 0x7FFFFFFF, 0x20000000}));
    u.control[Ivc2::kCofa1] = 0;
    u.acc(3, 0x1E, 0x13, 0x4000'0001'0001'FFFF, 0x4000'0001'0001'0003);
    CHECK(u.set1_is({6, 4, 0x7FFFFFFF, 0x40000000}) && (u.control[Ivc2::kCofa1] & 0xFF) == 4);
    u.acc(3, 0x1E, 0x1B, 0x4000'0001'0001'FFFF, 0x4000'0001'0001'0003);
    CHECK(u.set1_is({12, 2, 0x7FFFFFFD, 0x20000000}));
    // with a constant: bytes of a funnel, sums of two registers
    u.acc(0xFB, 0x1C, 0x04, 0x0807060504030201, 0x1817161514131211);  // unsigned bytes from 4 up, times -5
    CHECK(u.set1_is({u32(-5 * 0x15), u32(-5 * 0x16), u32(-5 * 0x17), u32(-5 * 0x18), u32(-5 * 1), u32(-5 * 2), u32(-5 * 3), u32(-5 * 4)}));
    u.acc(20, 0x1F, 0x10, 0xFF, 0x01);
    CHECK(u.control[Ivc2::kAcc1] == 0x100 * 20 && u.control[Ivc2::kAcc1 + 1] == 0);
    u.acc(1, 0x1F, 0x14, 0xFF, 0x01);
    CHECK(u.control[Ivc2::kAcc1] == 0x100 * 21);
    // the same funnel without a factor in the first slot
    u.control[Ivc2::kCsar0] = 7;
    u.acc(0, 0x1F, 0x00, 0x0807060504030201, 0x1817161514131211, Slot::P0Short);
    CHECK(u.set0_is({0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 1}));
}

void ivc2_slots() {
    const Unit u;
    const u32 add = op28(0, 0x01, 1, 2, 3), logic = op28(0x24, 0x14, 1, 2, 3), product = op28(0, 0x1E, 1, 2, 8);
    CHECK(u.knows(Slot::P0Short, add) && !u.knows(Slot::P0, add) && u.knows(Slot::P1, add));
    CHECK(!u.knows(Slot::P0Short, logic) && u.knows(Slot::P0, logic) && u.knows(Slot::P1, logic));
    CHECK(!u.knows(Slot::P0Short, product) && !u.knows(Slot::P0, product) && u.knows(Slot::P1, product));
    CHECK(u.knows(Slot::P0Short, 0) && u.knows(Slot::P0, 0) && u.knows(Slot::P1, 0));
    // Without a meaning: they are refused, not passed over.
    CHECK(!u.knows(Slot::P1, op28(1, 0x01, 1, 2, 3)) && !u.knows(Slot::P1, op28(0, 0x0E, 1, 2, 3)));
    CHECK(!u.knows(Slot::P1, op28(0xFF, 0x14, 1, 2, 3)) && !u.knows(Slot::P1, op28(1, 0x1E, 1, 2, 0x13)));
    CHECK(!u.knows(Slot::P1, op28(0, 0x12, 1, 2, 0x02)) && !u.knows(Slot::P1, op28(0, 0x10, 1, 0x0C, 3)));

    // Moves to and from the core's registers, in the long first slot.
    Unit m;
    m.gpr[5] = 0x89ABCDEF;
    m.go(Slot::P0, 0x35u << 20 | 0xF0080);  // the low half of register 19
    m.go(Slot::P0, 0x35u << 20 | 0xF1080);  // the high half
    CHECK(m.reg[19] == 0x89ABCDEF'89ABCDEF);
    m.reg[2] = 0x11111111'22222222;
    m.go(Slot::P0, 0x26u << 20 | 0xF0010);
    m.go(Slot::P0, 0x27u << 20 | 0xF1010);
    CHECK(m.gpr[6] == 0x22222222 && m.gpr[7] == 0x11111111);
    m.go(Slot::P0, 0x85u << 20 | 0xF0060);  // control register 24
    m.go(Slot::P0, 0x88u << 20 | 0xF0070);
    CHECK(m.control[24] == 0x89ABCDEF && m.gpr[8] == 0x89ABCDEF);
    CHECK(!m.knows(Slot::P0, 0x25u << 20 | 0xF0020));  // there is no control register 2

    // The core's own form of the same operations.
    const auto core = [](u32 first, u32 second, Slot slot, u32 expected) {
        Slot s = Slot::P0Short;
        u32 insn = 0;
        return Ivc2::from_core_form(first, second, s, insn) && s == slot && insn == expected;
    };
    CHECK(core(0xF037, 1 << 6 | 2 << 1, Slot::P1, add));
    CHECK(core(0xF037, 1 << 11 | 1 << 6 | 2 << 1, Slot::P1, logic));
    CHECK(core(0xF087, 1 << 11 | 1 << 6 | 2 << 1 | 1, Slot::P1, product));
    CHECK(core(0xF357, 0xF008, Slot::P0, 0x35u << 20 | 0xF0080));
    CHECK(core(0xF857, 0xF00A, Slot::P0, 0x85u << 20 | 0xF00A0));
    CHECK(core(0xFFE7, 0x19 << 11 | 4 << 6 | 3 << 1, Slot::P1, 0xFFu << 20 | 0x16u << 15 | 4u << 10 | 1u << 8 | 0xFE));
    CHECK(core(0xFA47, 0x15 << 11 | 7 << 6 | 1 << 1, Slot::P1, op28(0x24, 0x15, 1, 0x06, 7)));
    CHECK(core(0xF637, 3 << 11 | 2 << 6 | 2 << 1, Slot::P1, op28(0x2B, 0x14, 2, 2, 3)));  // a shuffle
    CHECK(!core(0xFC07, 3 << 11, Slot::P1, 0));
    CHECK(!core(0xF007, 0x1F << 11, Slot::P1, 0));
}

// ---------------------------------------------------------------- in the core

constexpr u32 kVec = 0x800000, kMain = 0x801000, kBundles = 0x802000, kData = 0x810000;

struct Rig {
    Bus bus;
    Diagnostics diag;
    std::shared_ptr<Ram> ram = std::make_shared<Ram>(0x20000);
    MepCpu cpu{bus, diag};

    Rig() {
        bus.map_ram(0x800000, ram, 0, 0x20000, "sram");
        bus.set_observer(&diag);
        cpu.media_core = true;
        cpu.reset();
        cpu.ctrl[mepreg::cfg] = 0x08;
        cpu.set_pc(kMain);
    }
    Rig(const Rig&) = delete;
    void load(const Asm& a, u32 base) { CHECK(bus.write_block(base, a.bytes())); }
    u32 mem32(u32 addr) {
        u32 v = 0;
        CHECK(bus.read(addr, 4, v));
        return v;
    }
    void put64(u32 addr, u64 v) {
        CHECK(bus.write(addr, 4, static_cast<u32>(v)));
        CHECK(bus.write(addr + 4, 4, static_cast<u32>(v >> 32)));
    }
};

// The three shapes of a bundle.
void with16(Asm& a, u32 core, u32 p0, u32 p1) { a.w(core); a.w(p0 >> 4 & 0xFFFF); a.w((p0 & 15) << 12 | p1 >> 16); a.w(p1 & 0xFFFF); }
void with32(Asm& a, u32 core, u32 ext, u32 p1) { a.w(core); a.w(ext); a.w(p1 >> 16); a.w(p1 & 0xFFFF); }
void without(Asm& a, u32 p0, u32 p1) { with16(a, 0xF007 | (p0 >> 20) << 4, p0 & 0xFFFFF, p1); }

constexpr u32 kNop = 0, kRet = 0x7002;

void ivc2_bundles() {
    Rig rig;
    auto& c = rig.cpu;
    Asm a(kMain);
    a.li(r1, kBundles);
    a.w(0x181F);  // jsrv r1
    a.label("back");
    a.movi8(r9, 1);
    a.label("end");
    a.bra("end");
    rig.load(a, kMain);

    Asm b(kBundles);
    // All parts see the registers from before: the two registers change places while the
    // core stores one of them.
    with32(b, 0xF34E, 0x0000, op28(0, 0x10, 4, 0, 3));  // smcp c3,0(r4) | cpmov c3,c4
    with16(b, 0x0000, op28(0, 0x10, 5, 0, 6), op28(0, 0x10, 6, 0, 5));
    without(b, op28(0x27, 0x14, 7, 8, 9), op28(0x25, 0x14, 7, 8, 10));
    // A loop: the block ends one bundle after the one the instruction names.
    with32(b, 0xE209, 0x0008, kNop);  // repeat r2, the bundle 16 bytes on
    with16(b, 0x6004 | r5 << 8, kNop, kNop);
    with16(b, 0x6004 | r6 << 8, kNop, op28(0, 0x01, 11, 12, 11));
    with16(b, 0x6004 | r7 << 8, kNop, kNop);
    with16(b, 0x6004 | r8 << 8, kNop, kNop);
    with16(b, kRet, kNop, kNop);
    rig.load(b, kBundles);

    c.gpr[2] = 3;  // the block runs one time more
    c.gpr[4] = kData;
    c.vector.reg[3] = 0x1111111122222222;
    c.vector.reg[4] = 0x3333333344444444;
    c.vector.reg[5] = 5;
    c.vector.reg[6] = 6;
    c.vector.reg[7] = 0xF0;
    c.vector.reg[8] = 0xFF;
    c.vector.reg[12] = 1;
    CHECK(c.run(60).reason == StopReason::Budget && !rig.diag.stopped());
    CHECK(rig.mem32(kData) == 0x22222222 && rig.mem32(kData + 4) == 0x11111111);
    CHECK(c.vector.reg[3] == 0x3333333344444444 && c.vector.reg[5] == 6 && c.vector.reg[6] == 5);
    CHECK(c.vector.reg[9] == 0x0F && c.vector.reg[10] == 0xFF);
    CHECK(c.gpr[5] == 4 && c.gpr[6] == 4 && c.gpr[7] == 4 && c.gpr[8] == 1 && c.vector.reg[11] == 4);
    // Back in the core's mode, with the address the call left.
    CHECK(c.gpr[9] == 1 && c.pc() == a.address_of("end") && !(c.ctrl[mepreg::psw] & meppsw::om));
    CHECK(c.ctrl[mepreg::lp] == (a.address_of("back") | 1));
}

void ivc2_mode_changes() {
    // A call from bundles into the core's mode and back, a call between bundles, and an
    // interrupt that comes in the middle.
    Rig rig;
    auto& c = rig.cpu;
    Asm v(kVec);
    v.org(kVec + 0x30 + 4 * 15);
    v.jmp24(kMain + 0x200);
    rig.load(v, kVec);
    Asm h(kMain + 0x200);
    h.ldc(r10, c_epc);
    h.ldc(r11, c_psw);
    h.movi8(r12, 0);
    h.stcb(r12, 1);  // register 1: clears what the edge left
    h.reti();
    rig.load(h, kMain + 0x200);
    Asm f(kMain);
    f.addi(r1, 1);
    f.ret();
    rig.load(f, kMain);

    Asm b(kBundles);
    b.label("loop");
    with32(b, 0xD80B | ((kMain - kBundles) >> 1 & 0x7F) << 4, (kMain - kBundles) >> 8 & 0xFFFF, kNop);  // bsrv
    with16(b, 0x6004 | r2 << 8, kNop, kNop);
    with32(b, 0xD809 | (16 >> 1) << 4, 0, kNop);  // bsr, two bundles on
    with16(b, 0xB000 | (static_cast<u32>(-24) & 0xFFE), kNop, kNop);  // bra loop
    with16(b, 0x6004 | r3 << 8, kNop, kNop);
    with16(b, kRet, kNop, kNop);
    rig.load(b, kBundles);
    c.ctrl[mepreg::psw] = meppsw::om;
    c.set_pc(kBundles);
    c.run(8 * 5);
    CHECK(!rig.diag.stopped() && c.gpr[1] == 5 && c.gpr[2] == 5 && c.gpr[3] == 5 && c.pc() == kBundles);

    c.control_bus_write(4, 0x77777777);
    c.control_bus_write(5, 0x77777777);
    c.control_bus_write(2, 0x8000);
    c.ctrl[mepreg::psw] = meppsw::om | meppsw::iec | meppsw::hie;
    c.run(3);  // on the bundle after the first call
    CHECK(c.pc() == kBundles + 8);
    c.set_irq(15, true);
    c.run(1);
    c.set_irq(15, false);
    c.run(5 + 5 + 2 * 8);  // the rest of the handler, of the loop, and two more times round
    CHECK(!rig.diag.stopped() && c.gpr[10] == (kBundles + 8 | 1) && !(c.gpr[11] & meppsw::om));
    CHECK((c.ctrl[mepreg::psw] & meppsw::om) && c.gpr[1] == 8 && c.gpr[2] == 8 && c.gpr[3] == 8);
}

void ivc2_memory() {
    Rig rig;
    auto& c = rig.cpu;
    auto& vr = c.vector.reg;
    rig.put64(kData, 0x8877665544332280);
    rig.put64(kData + 8, 0x0123456789ABCDEF);
    Asm a(kMain);
    a.w(0x3143);                  // lmcpi c1,(r4+)
    a.w(0x3241);                  // lwcpi c2,(r4+)
    a.w(0x334B);                  // lmcp c3,(r4), whose low bits are ignored
    a.w2(0xF44D, 0xFFF4);         // lwcp c4,-12(r4)
    a.w2(0xF555, 0x4002);         // lbcpa c5,(r5+),2
    a.w2(0xF655, 0xD0FE);         // lhucpa c6,(r5+),-2
    a.w2(0xF756, 0x5006);         // lhcp c7,6(r5)
    a.w2(0xF856, 0xC007);         // lbucp c8,7(r5)
    a.w(0x3162);                  // smcpi c1,(r6+)
    a.w2(0xF165, 0x0001);         // sbcpa c1,(r6+),1
    a.w2(0xF165, 0x1003);         // shcpa c1,(r6+),3: over the byte, as an odd address is not possible
    a.w2(0xF166, 0x1FF8);         // shcp c1,-8(r6)
    a.label("end");
    a.bra("end");
    rig.load(a, kMain);
    c.gpr[4] = c.gpr[5] = kData;
    c.gpr[6] = kData + 0x100;
    c.run(40);
    CHECK(!rig.diag.stopped() && c.gpr[4] == kData + 12 && c.gpr[5] == kData && c.gpr[6] == kData + 0x10C);
    CHECK(vr[1] == 0x8877665544332280 && vr[2] == 0xFFFFFFFF89ABCDEF && vr[3] == 0x0123456789ABCDEF);
    CHECK(vr[4] == 0x44332280 && vr[5] == 0xFFFFFFFFFFFFFF80 && vr[6] == 0x4433 && vr[7] == 0xFFFFFFFFFFFF8877 && vr[8] == 0x88);
    CHECK(rig.mem32(kData + 0x100) == 0x44332280 && rig.mem32(kData + 0x104) == 0x88772280);
    CHECK(rig.mem32(kData + 0x108) == 0x00002280);

    // The step after an access: ten bits, the upper two inverted when bit 7 is set.
    const auto step = [](u32 field) {
        Rig r;
        Asm b(kMain);
        b.w2(0xF145, 0x7000 | field);  // lmcpa c1,(r4+),step
        b.label("end");
        b.bra("end");
        r.load(b, kMain);
        r.cpu.gpr[4] = kData;
        r.cpu.run(4);
        CHECK(!r.diag.stopped());
        return static_cast<std::int32_t>(r.cpu.gpr[4] - kData);
    };
    CHECK(step(0x008) == 8 && step(0x078) == 0x78 && step(0x100) == 0x100 && step(0x178) == 0x178);
    CHECK(step(0x380) == 0x80 && step(0x3F8) == 0xF8 && step(0x280) == 0x180);
    CHECK(step(0x0F8) == -8 && step(0x080) == -0x80 && step(0x300) == -0x100 && step(0x200) == -0x200);
    CHECK(step(0x180) == -0x180);

    // Branches on the first of the flags.
    const auto taken = [](u32 kind, u32 flags) {
        Rig r;
        Asm b(kMain);
        b.w2(0xD800 | kind, 3);  // to the third instruction
        b.movi8(r1, 1);
        b.movi8(r2, 1);
        b.label("end");
        b.bra("end");
        r.load(b, kMain);
        r.cpu.vector.control[Ivc2::kCc] = flags;
        r.cpu.run(10);
        CHECK(!r.diag.stopped() && r.cpu.gpr[2] == 1);
        return r.cpu.gpr[1] == 0;
    };
    CHECK(taken(4, 0) && taken(4, 0xF0) && !taken(4, 0x0F) && !taken(5, 0) && !taken(5, 0xF0) && taken(5, 0x0F));
}

// The stepping accesses to a ring: at its last element the address goes back to the first, and
// otherwise on by the step.
void ivc2_rings() {
    enum { kStore1, kStore2, kStore4, kStore8, kLoad1, kLoad2, kLoad4, kLoad8 };
    struct Ring {
        u32 mb0, me0, mb1, me1;
    };
    struct Result {
        bool stopped;
        u32 address;
        u64 loaded;
        std::unique_ptr<Rig> rig;
    };
    // One access of c1 at (r4), in the core's mode or as a bundle's part.
    const auto go = [](unsigned kind, unsigned which, unsigned step, u32 address, Ring ring, bool bundle = false) {
        Result r{false, 0, 0, std::make_unique<Rig>()};
        auto& c = r.rig->cpu;
        Asm a(kMain);
        a.w2(0xF145, kind << 12 | which << 10 | step);
        a.w2(0, 0);
        r.rig->load(a, kMain);
        c.ctrl[mepreg::psw] = bundle ? u32{meppsw::om} : 0;
        c.write_ctrl(mepreg::mb0, ring.mb0);
        c.write_ctrl(mepreg::me0, ring.me0);
        c.write_ctrl(mepreg::mb1, ring.mb1);
        c.write_ctrl(mepreg::me1, ring.me1);
        c.gpr[4] = address;
        c.vector.reg[1] = 0x1122334455667788;
        r.rig->put64(address & ~7u, 0x8182838485868788);
        c.run(1);
        r.stopped = r.rig->diag.stopped();
        r.address = c.gpr[4];
        r.loaded = c.vector.reg[1];
        return r;
    };
    constexpr unsigned k0 = 2, k1 = 3;
    // A ring of five elements that begins at no round place; the registers have its lower half.
    const Ring ring{kData + 0x108, kData + 0x128, kData + 0x208, kData + 0x210};
    for (bool bundle : {false, true}) {
        const Result on = go(kLoad8, k0, 8, kData + 0x120, ring, bundle), round = go(kLoad8, k0, 8, kData + 0x128, ring, bundle);
        CHECK(!on.stopped && on.address == kData + 0x128 && on.loaded == 0x8182838485868788);
        CHECK(!round.stopped && round.address == kData + 0x108 && round.loaded == 0x8182838485868788);
    }
    // The second ring is another one.
    CHECK(go(kLoad8, k1, 8, kData + 0x128, ring).address == kData + 0x130);
    CHECK(go(kLoad8, k1, 8, kData + 0x210, ring).address == kData + 0x208);
    CHECK(go(kLoad8, k0, 8, kData + 0x210, ring).address == kData + 0x218);
    // The address as it was decides, not the step: past the end there is no way back, and
    // a step down from the end goes to the beginning too.
    CHECK(go(kLoad8, k0, 16, kData + 0x120, ring).address == kData + 0x130);
    CHECK(go(kLoad8, k0, 0x0F8, kData + 0x128, ring).address == kData + 0x108);
    CHECK(go(kLoad8, k0, 0x0F8, kData + 0x108, ring).address == kData + 0x100);
    CHECK(go(kLoad8, k0, 0x380, kData + 0x120, ring).address == kData + 0x1A0);
    // Only the bits up to the highest of the two registers are compared and replaced.
    const Ring low{0x10, 0x30, 0, 0};
    CHECK(go(kLoad8, k0, 8, kData + 0x130, low).address == kData + 0x110);
    CHECK(go(kLoad8, k0, 8, kData + 0x170, low).address == kData + 0x150);
    CHECK(go(kLoad8, k0, 8, kData + 0x1E8, {0x100, 0x0E8, 0, 0}).address == kData + 0x1F0);
    CHECK(go(kLoad8, k0, 8, kData + 0x0E8, {0x100, 0x0E8, 0, 0}).address == kData + 0x100);
    // Every size. The lowest bits do not count for the access, but do for the comparison.
    CHECK(go(kLoad1, k0, 1, kData + 0x131, {0x11, 0x31, 0, 0}).loaded == 0xFFFFFFFFFFFFFF87);
    CHECK(go(kLoad1, k0, 1, kData + 0x131, {0x11, 0x31, 0, 0}).address == kData + 0x111);
    CHECK(go(kLoad2, k0, 2, kData + 0x130, low).address == kData + 0x110 && go(kLoad2, k0, 2, kData + 0x131, low).address == kData + 0x133);
    CHECK(go(kLoad2, k0, 2, kData + 0x131, low).loaded == 0xFFFFFFFFFFFF8788);
    CHECK(go(kLoad4, k0, 4, kData + 0x130, low).address == kData + 0x110 && go(kLoad4, k0, 4, kData + 0x134, low).loaded == 0xFFFFFFFF81828384);
    const auto stored = [&](unsigned kind, u32 at) {
        const Result r = go(kind, k0, 4, at, low);
        CHECK(!r.stopped && r.address == kData + 0x110 && r.loaded == 0x1122334455667788);
        return u64{r.rig->mem32(kData + 0x134)} << 32 | r.rig->mem32(kData + 0x130);
    };
    CHECK(stored(kStore1, kData + 0x130) == 0x8182838485868788 && stored(kStore2, kData + 0x130) == 0x8182838485867788);
    CHECK(stored(kStore4, kData + 0x130) == 0x8182838455667788 && stored(kStore8, kData + 0x130) == 0x1122334455667788);
    // Without a meaning: the fourth form, a load without a sign, a ring that nobody set.
    CHECK(go(kLoad8, 1, 8, kData, ring).stopped && go(12, k0, 1, kData, ring).stopped && go(13, k1, 2, kData, ring).stopped);
    const Result unset = go(kLoad8, k0, 8, kData, {0, 0, 1, 2});
    CHECK(unset.stopped && unset.address == kData && unset.loaded == 0x1122334455667788);
    CHECK(go(kLoad8, k1, 8, kData, {1, 2, 0, 0}).stopped);
}

// Venezia's own pitch shifter for one channel (3.65, 0087FF10), the only program of the firmware
// that goes round a ring with these: 1,024 samples of 8.24 behind its settings, on a multiple of 8.
struct PitchShifter {
    static constexpr u32 kImage = 0x800000, kFunction = 0x87FF10, kIn = 0x40000000, kOut = 0x40010000, kStack = 0x4002F000,
                         kEnd = 0x40030000;
    Bus bus;
    Diagnostics diag;
    MepCpu cpu{bus, diag};
    explicit PitchShifter(const std::filesystem::path& file) {
        std::ifstream in(file, std::ios::binary);
        const std::vector<char> elf((std::istreambuf_iterator<char>(in)), {});
        u32 at, size;  // of its second segment
        CHECK(elf.size() > 0x100);
        std::memcpy(&at, &elf[0x34 + 32 + 4], 4);
        std::memcpy(&size, &elf[0x34 + 32 + 16], 4);
        CHECK(std::size_t{at} + size <= elf.size() && size > 0x10'0000 && size < 0x20'0000);
        const auto image = std::make_shared<Ram>(0x20'0000);
        std::memcpy(image->bytes().data(), &elf[at], size);
        bus.map_ram(kImage, image, 0, 0x20'0000, "image");
        bus.map_ram(kIn, std::make_shared<Ram>(0x4'0000), 0, 0x4'0000, "memory");
        bus.set_observer(&diag);
        cpu.media_core = true;
    }
    void put(u32 at, u32 v) { CHECK(bus.write(at, 4, v)); }
    std::int32_t get(u32 at) {
        u32 v = 0;
        CHECK(bus.read(at, 4, v));
        return static_cast<std::int32_t>(v);
    }
    static u32 ring(u32 settings) { return (settings + 12 + 7) & ~7u; }
    void run(u32 settings, u32 samples) {
        cpu.reset();
        cpu.ctrl[mepreg::psw] = meppsw::om;
        cpu.ctrl[mepreg::lp] = kEnd;
        put(kStack, 0);  // the first channel
        cpu.gpr[15] = kStack;
        cpu.gpr[1] = kIn;
        cpu.gpr[2] = kOut;
        cpu.gpr[3] = samples;
        cpu.gpr[4] = settings;
        cpu.set_pc(kFunction);
        for (u32 n = 0; cpu.pc() != kEnd; n++) {
            CHECK(n < samples * 400 + 400 && cpu.run(1).reason == StopReason::Budget);
        }
        CHECK(!diag.stopped());
    }
};

void ivc2_pitch_shifter() {
    const auto file = std::filesystem::path(env_or_skip("VITAEMU_FW_365")) / "fs_dec" / "os0" / "kd" / "vnzimg.elf";
    if (!std::filesystem::exists(file))
        throw TestSkip("no fs_dec/os0/kd/vnzimg.elf");
    PitchShifter p(file);
    constexpr u32 kOne = 1 << 24, kHalfWay = 32 * kOne;
    // The same samples give the same sound wherever in the ring they begin and wherever the ring
    // is; around it lies something loud that must not be heard.
    std::mt19937 random(5);
    std::vector<u32> sound(1024);
    for (u32& v : sound)
        v = random() % (2 * kOne) - kOne;
    std::vector<std::int32_t> expected;
    for (u32 settings : {0x40021340u, 0x40027FE4u, 0x40021000u}) {
        const u32 ring = PitchShifter::ring(settings);
        for (u32 position = 0; position < 1024; position += position % 32 < 8 ? 1 : 8) {
            for (u32 at = settings - 64; at < settings + 0x1080; at += 4)
                p.put(at, 0x7F000000);
            for (u32 i = 0; i < 1024; i++)
                p.put(ring + 4 * ((position + i) % 1024), sound[i]);
            p.put(settings, kOne + kOne / 3);
            p.put(settings + 4, position);
            p.put(settings + 8, kHalfWay + 0x12345678 % kHalfWay);
            for (u32 i = 0; i < 8; i++)
                p.put(PitchShifter::kIn + 4 * i, sound[i] / 2);
            p.run(settings, 8);
            CHECK(p.get(settings + 4) == static_cast<std::int32_t>((position + 8) % 1024));
            std::vector<std::int32_t> out;
            for (u32 i = 0; i < 8; i++)
                out.push_back(p.get(PitchShifter::kOut + 4 * i));
            if (expected.empty())
                expected = out;
            CHECK(out == expected && out[0] != 0 && out[0] != out[7]);
        }
    }
    // A tone of 32 samples comes out one of 16 when the ratio is two.
    constexpr u32 kSettings = 0x40021340, kSamples = 0x3000;
    const double turn = 2 * 3.14159265358979323846 / 32;
    for (u32 at = kSettings; at < kSettings + 0x1080; at += 4)
        p.put(at, 0);
    p.put(kSettings, 2 * kOne);
    p.put(kSettings + 8, kHalfWay);
    for (u32 i = 0; i < kSamples; i++)
        p.put(PitchShifter::kIn + 4 * i, static_cast<u32>(static_cast<std::int32_t>(std::lround(std::sin(turn * i) * kOne / 2))));
    p.run(kSettings, kSamples);
    const auto strength = [&](double per_sample) {
        double re = 0, im = 0;
        for (u32 i = 1024; i < kSamples; i++) {
            const double v = p.get(PitchShifter::kOut + 4 * i) / double{kOne};
            re += v * std::cos(per_sample * i);
            im += v * std::sin(per_sample * i);
        }
        return 2 * std::sqrt(re * re + im * im) / (kSamples - 1024);
    };
    CHECK(strength(2 * turn) > 0.2 && strength(turn) < 0.01);
}

// The bit reader. Its instruction is `dsp rn, rm, code`; here it is given what rn and rm hold.
struct Bits {
    BitReader unit;
    enum { kPeek = 0x1000, kSkip = 0x2000, kPush = 0x3000, kRead = 0x8010, kWrite = 0x9010 };
    enum { kControl, kWord, kExtra, kExtraCount, kPosition, kStatus };
    u32 op(unsigned code, u32 rn, u32 rm = 0) {
        CHECK(unit.execute(static_cast<std::uint16_t>(code), rn, rm));
        return rn;
    }
    bool refuses(unsigned code, u32 rn, u32 rm = 0) { return !unit.execute(static_cast<std::uint16_t>(code), rn, rm); }
    u32 get(unsigned which) { return op(kRead + which, 0); }
    void set(unsigned which, u32 value) { op(kWrite + which, value); }
    // As a decoder begins: nothing read, 32 bits wanted. What is still wanted after `bytes`.
    u32 begin(u32 control, std::initializer_list<unsigned> bytes) {
        for (unsigned which : {kWord, kExtra, kExtraCount, kPosition})
            set(which, 0);
        set(kControl, control);
        set(kStatus, 1);
        u32 wanted = 32;
        for (unsigned byte : bytes)
            wanted = op(kPush, wanted, byte);
        return wanted;
    }
};

void bit_reader_moves_bits() {
    Bits b;
    CHECK(b.begin(0, {0x12, 0x34, 0x56, 0x78}) == 0);
    CHECK(b.get(Bits::kWord) == 0x12345678 && b.get(Bits::kPosition) == 32);
    CHECK(b.op(Bits::kPeek, 0, 4) == 1 && b.op(Bits::kPeek, 0, 32) == 0x12345678 && b.op(Bits::kPeek, 9, 0) == 0);
    // Four bits used and none in reserve: four are asked for, and a byte brings four too many.
    CHECK(b.op(Bits::kSkip, 4) == 4 && b.get(Bits::kPosition) == 32);
    CHECK(b.op(Bits::kPush, 4, 0x9A) == 0xFFFFFFFC);
    CHECK(b.get(Bits::kWord) == 0x23456789 && b.get(Bits::kExtra) == 0xA && b.get(Bits::kExtraCount) == 4);
    CHECK(b.get(Bits::kPosition) == 36);
    // Three of those are enough for the next, and the last one is not for the one after.
    CHECK(b.op(Bits::kSkip, 3) == 0xFFFFFFFF && b.get(Bits::kWord) == 0x1A2B3C4D);
    CHECK(b.op(Bits::kSkip, 5) == 4 && b.get(Bits::kWord) == 0x3456789A && b.get(Bits::kPosition) == 40);
    // All of the word at once.
    CHECK(b.begin(0, {1, 2, 3, 4}) == 0 && b.op(Bits::kSkip, 32) == 32);
    // And a code of 32 zeros with its one, which a damaged stream can have.
    CHECK(b.begin(0, {0, 0, 0, 0}) == 0 && b.op(Bits::kSkip, 33) == 33);
    u32 wanted = 33;
    for (unsigned byte : {0x80, 0x12, 0x34, 0x56, 0x78})
        wanted = b.op(Bits::kPush, wanted, byte);
    CHECK(wanted == 0xFFFFFFF9 && b.get(Bits::kWord) == 0x002468AC && b.get(Bits::kExtraCount) == 7);
}

void bit_reader_watches_zeros() {
    Bits b;
    // An emulation prevention byte goes away when asked, and the bits wanted stay wanted.
    CHECK(b.begin(1, {0, 0, 3}) == 16 && b.get(Bits::kStatus) == 1 && b.get(Bits::kPosition) == 16);
    CHECK(b.op(Bits::kPush, 16, 1) == 8 && b.get(Bits::kStatus) == 1 && b.op(Bits::kPush, 8, 0xAB) == 0);
    CHECK(b.get(Bits::kWord) == 0x000001AB);
    CHECK(b.begin(0, {0, 0, 3, 1}) == 0 && b.get(Bits::kWord) == 0x00000301);
    CHECK(b.begin(1, {0, 3, 0, 3}) == 0 && b.get(Bits::kWord) == 0x00030003);  // one zero is not two
    // Zeros counted, and the start code after them when asked.
    CHECK(b.begin(3, {0}) == 24 && b.get(Bits::kStatus) == 2);
    CHECK(b.begin(3, {0, 0}) == 16 && b.get(Bits::kStatus) == 3);
    CHECK(b.begin(3, {0, 0, 0}) == 8 && b.get(Bits::kStatus) == 3);
    CHECK(b.begin(3, {0, 0, 0, 1}) == 0 && b.get(Bits::kStatus) == 0);
    CHECK(b.begin(1, {0, 0, 1}) == 8 && b.get(Bits::kStatus) == 1);
    // The bit with which a program marks the end is its own.
    b.begin(3, {0, 0});
    b.set(Bits::kStatus, 7);
    b.op(Bits::kPush, 16, 1);
    CHECK(b.get(Bits::kStatus) == 4);
}

void bit_reader_instruction() {
    CHECK(Bits().refuses(Bits::kPeek, 0, 33) && Bits().refuses(Bits::kSkip, 34) && Bits().refuses(Bits::kPush, 0));
    CHECK(Bits().refuses(Bits::kRead + 7, 0) && Bits().refuses(Bits::kWrite + 7, 0) && Bits().refuses(0x4000, 0));
    CHECK(Bits().refuses(unsigned{Bits::kWrite} + Bits::kExtraCount, 8));
    {
        Bits b;  // more pushed while there is a reserve: the unit's answer is not known
        b.begin(0, {1, 2, 3, 4});
        b.op(Bits::kPush, b.op(Bits::kSkip, 4), 5);
        CHECK(b.refuses(Bits::kPush, 4, 6));
    }
    const auto run = [](bool media, u32 code, u32 r1_in, u32 r2_in, u32& r1_out) {
        Rig rig;
        rig.cpu.media_core = media;
        Asm a(kMain);
        a.w2(0xF120, code);  // dsp $1, $2, code
        rig.load(a, kMain);
        rig.cpu.gpr[1] = r1_in;
        rig.cpu.gpr[2] = r2_in;
        rig.cpu.run(1);
        r1_out = rig.cpu.gpr[1];
        return !rig.diag.stopped();
    };
    u32 out = 0;
    CHECK(run(true, Bits::kPush, 32, 0x55, out) && out == 24);
    CHECK(!run(true, 0x7000, 32, 0x55, out) && !run(false, Bits::kPush, 32, 0x55, out));
}

void ivc2_stops() {
    const auto stops = [](bool bundles, bool media, std::initializer_list<u32> words) {
        Rig rig;
        rig.cpu.media_core = media;
        Asm a(kMain);
        for (u32 w : words)
            a.w(w);
        rig.load(a, kMain);
        rig.cpu.ctrl[mepreg::psw] = bundles ? u32{meppsw::om} : 0;
        rig.cpu.run(1);
        return rig.diag.stopped() && rig.diag.report().pc == kMain;
    };
    CHECK(!stops(true, true, {0, 0, 0, 0}));
    CHECK(stops(true, true, {0, 0, 0x0F00, 0}));       // a second slot without a meaning
    CHECK(stops(true, true, {0, 0x7000, 0, 0}));       // a first one
    CHECK(stops(true, true, {0xC101, 5, 0x1000, 0}));  // bits left over beside 32
    CHECK(stops(true, true, {0x0006, 0, 0, 0}));       // the core's part
    CHECK(!stops(false, true, {0xF037, 0x0044, 0, 0}) && stops(false, true, {0xF037, 0xF800, 0, 0}));
    // A core without the unit has none of this.
    CHECK(stops(false, false, {0xF145, 0x7808}) && stops(false, false, {0xF037, 0x0044}) && stops(false, false, {0x3142}) && stops(false, false, {0x181F}));
}

}  // namespace

void register_ivc2_tests(std::map<std::string, std::function<void()>>& tests) {
    tests["ivc2_elements"] = ivc2_elements;
    tests["ivc2_flags"] = ivc2_flags;
    tests["ivc2_shuffles"] = ivc2_shuffles;
    tests["ivc2_accumulators"] = ivc2_accumulators;
    tests["ivc2_products"] = ivc2_products;
    tests["ivc2_slots"] = ivc2_slots;
    tests["ivc2_bundles"] = ivc2_bundles;
    tests["ivc2_mode_changes"] = ivc2_mode_changes;
    tests["ivc2_memory"] = ivc2_memory;
    tests["ivc2_rings"] = ivc2_rings;
    tests["ivc2_pitch_shifter"] = ivc2_pitch_shifter;
    tests["ivc2_stops"] = ivc2_stops;
    tests["bit_reader_moves_bits"] = bit_reader_moves_bits;
    tests["bit_reader_watches_zeros"] = bit_reader_watches_zeros;
    tests["bit_reader_instruction"] = bit_reader_instruction;
}
