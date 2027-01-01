// VFPU tests. Expected values come from the rules of the register names and from the
// mathematics of the operations.
#include <bit>
#include <cmath>
#include <limits>
#include <memory>
#include <numbers>
#include <string>
#include <vector>

#include "allegrex_asm.h"
#include "core/bus.h"
#include "core/diagnostics.h"
#include "cpu/allegrex/allegrex.h"
#include "cpu/allegrex/vfpu_exact.h"
#include "test_util.h"

namespace vitaemu {

using namespace allegrexasm;

namespace {

constexpr std::uint32_t kMain = 0x88000000, kVector = 0x88070000, kData = 0x88080000;
constexpr double kPi = std::numbers::pi;

// Fixed parts of the instructions.
constexpr std::uint32_t vadd = 0x60000000, vsub = 0x60800000, vsbn = 0x61000000, vdiv = 0x63800000, vmul = 0x64000000,
                        vdot = 0x64800000, vscl = 0x65000000, vhdp = 0x66000000, vcrs = 0x66800000, vdet = 0x67000000,
                        vcmp = 0x6C000000, vmin = 0x6D000000, vmax = 0x6D800000, vscmp = 0x6E800000, vsge = 0x6F000000,
                        vslt = 0x6F800000, vmov = 0xD0000000, vabs = 0xD0010000, vneg = 0xD0020000, vidt = 0xD0030000,
                        vsat0 = 0xD0040000, vsat1 = 0xD0050000, vzero = 0xD0060000, vone = 0xD0070000,
                        vrcp = 0xD0100000, vrsq = 0xD0110000, vsin = 0xD0120000, vcos = 0xD0130000, vexp2 = 0xD0140000,
                        vlog2 = 0xD0150000, vsqrt = 0xD0160000, vasin = 0xD0170000, vnrcp = 0xD0180000,
                        vnsin = 0xD01A0000, vrexp2 = 0xD01C0000, vrnds = 0xD0200000, vrndi = 0xD0210000,
                        vrndf1 = 0xD0220000, vrndf2 = 0xD0230000, vf2h = 0xD0320000, vh2f = 0xD0330000,
                        vsbz = 0xD0360000, vlgb = 0xD0370000, vuc2i = 0xD0380000, vc2i = 0xD0390000, vus2i = 0xD03A0000,
                        vs2i = 0xD03B0000, vi2uc = 0xD03C0000, vi2c = 0xD03D0000, vi2us = 0xD03E0000, vi2s = 0xD03F0000,
                        vsrt1 = 0xD0400000, vsrt2 = 0xD0410000, vbfy1 = 0xD0420000, vbfy2 = 0xD0430000,
                        vocp = 0xD0440000, vsocp = 0xD0450000, vfad = 0xD0460000, vavg = 0xD0470000, vsrt3 = 0xD0480000,
                        vsrt4 = 0xD0490000, vsgn = 0xD04A0000, vmfvc = 0xD0500000, vmtvc = 0xD0510000,
                        vt4444 = 0xD0590000, vt5551 = 0xD05A0000, vt5650 = 0xD05B0000, vcst = 0xD0600000,
                        vf2in = 0xD2000000, vf2iz = 0xD2200000, vf2iu = 0xD2400000, vf2id = 0xD2600000,
                        vi2f = 0xD2800000, vcmovt = 0xD2A00000, vcmovf = 0xD2A80000, vwbn = 0xD3000000,
                        vmmul = 0xF0000000, vtfm2 = 0xF0800000, vtfm3 = 0xF1000000, vtfm4 = 0xF1800000,
                        vmscl = 0xF2000000, vcrsp = 0xF2800000, vmmov = 0xF3800000, vmidt = 0xF3830000,
                        vmzero = 0xF3860000, vmone = 0xF3870000, vrot = 0xF3A00000;

struct Rig {
    Bus bus;
    Diagnostics diag;
    std::shared_ptr<Ram> ram = std::make_shared<Ram>(0x100000);
    Allegrex cpu{bus, diag};

    Rig() {
        bus.map_ram(0x08000000, ram, 0, 0x100000, "main");
        cpu.reset();
        cpu.set_pc(kMain);
        cpu.cop0[c0::status] = c0status::cu0 | c0status::cu1 | c0status::cu2;
        cpu.cop0[c0::ebase] = kVector;
    }
    ~Rig() = default;
    Rig(const Rig&) = delete;
    Rig& operator=(const Rig&) = delete;
    Rig(Rig&&) = delete;
    Rig& operator=(Rig&&) = delete;
    float f(int reg) const { return std::bit_cast<float>(cpu.vfpu.v[reg]); }
    void set(int reg, float value) { cpu.vfpu.v[reg] = std::bit_cast<std::uint32_t>(value); }
    // Fills the column vector at column c of matrix m.
    void column(int m, int c, float x, float y, float z = 0, float w = 0) {
        const float values[4] = {x, y, z, w};
        for (int i = 0; i < 4; i++)
            set(Asm::S(m, c, i), values[i]);
    }
    bool column_is(int m, int c, std::vector<float> expected, float within = 0) const {
        for (std::size_t i = 0; i < expected.size(); i++) {
            const float got = f(Asm::S(m, c, static_cast<int>(i)));
            if (!(std::fabs(got - expected[i]) <= within) && !(got == expected[i]))
                return false;
        }
        return true;
    }
    void poke(std::uint32_t addr, std::uint32_t v) { CHECK(bus.write(addr & 0x1FFFFFFF, 4, v)); }
    std::uint32_t mem32(std::uint32_t addr) {
        std::uint32_t v = 0;
        CHECK(bus.read(addr & 0x1FFFFFFF, 4, v));
        return v;
    }
};

template <typename F>
void program(Rig& rig, const F& body) {
    Asm a(kMain);
    body(a);
    a.halt();
    CHECK(rig.bus.write_block(kMain & 0x1FFFFFFF, a.bytes()));
    rig.cpu.set_pc(kMain);
    const RunResult result = rig.cpu.run(100000);
    if (rig.diag.stopped())
        throw TestFailure("stopped: " + rig.diag.report().kind + ": " + rig.diag.report().detail);
    CHECK(result.reason == StopReason::Sleep);
}

template <typename F>
bool stops(const F& body) {
    Rig rig;
    Asm a(kMain);
    body(a);
    a.halt();
    CHECK(rig.bus.write_block(kMain & 0x1FFFFFFF, a.bytes()));
    rig.cpu.run(1000);
    return rig.diag.stopped();
}

// The rule of the names, written by (matrix, column, row). A vector of 2 or 4 starts at row
// 0 or 2 and one of 3 at row 0 or 1 (bit 6); bit 5 turns it into a row of the matrix.
int expected_single(int name, int size, int i) {
    if (size == 1)
        return name;
    const int c = name & 3;
    const int m = name >> 2 & 7;
    const int turned = name >> 5 & 1;
    const int first = size == 3 ? name >> 6 & 1 : (name >> 6 & 1) * 2;
    const int along = (first + i) % 4;
    return turned ? Asm::S(m, along, c) : Asm::S(m, c, along);
}

TEST(vfpu_register_names) {
    for (int size = 1; size <= 4; size++) {
        for (int name = 0; name < 128; name++) {
            Rig rig;
            for (int i = 0; i < 128; i++)
                rig.cpu.vfpu.v[i] = 1000 + i;
            program(rig, [&](Asm& a) { a.v2(vmov, size, Asm::C(7, 0), name); });
            for (int i = 0; i < size; i++) {
                if (rig.cpu.vfpu.v[Asm::S(7, 0, i)] !=
                    static_cast<std::uint32_t>(1000 + expected_single(name, size, i)))
                    throw TestFailure("vector " + std::to_string(name) + " of " + std::to_string(size));
            }
            // The same name as the target.
            Rig to;
            to.column(7, 0, 1, 2, 3, 4);
            program(to, [&](Asm& a) { a.v2(vmov, size, name, Asm::C(7, 0)); });
            for (int i = 0; i < size; i++)
                CHECK(to.f(expected_single(name, size, i)) == static_cast<float>(i + 1));
        }
    }
    // Matrices: column j of the name is the vector that starts j columns further on.
    for (int size = 2; size <= 4; size++) {
        for (int name = 0; name < 128; name++) {
            Rig rig;
            for (int i = 0; i < 128; i++)
                rig.cpu.vfpu.v[i] = 1000 + i;
            const int target = name >> 2 & 1 ? Asm::M(0) : Asm::M(1);
            program(rig, [&](Asm& a) { a.v2(vmmov, size, target, name); });
            for (int j = 0; j < size; j++) {
                for (int i = 0; i < size; i++) {
                    const int column = (name & 3) + j;
                    const int source = expected_single((name & ~3) | column % 4, size, i);
                    if (rig.cpu.vfpu.v[Asm::S(target >> 2 & 7, j, i)] != static_cast<std::uint32_t>(1000 + source))
                        throw TestFailure("matrix " + std::to_string(name) + " of " + std::to_string(size));
                }
            }
        }
    }
}

TEST(vfpu_loads_and_moves) {
    Rig rig;
    for (int i = 0; i < 16; i++)
        rig.poke(kData + 4 * i, 100 + i);
    rig.cpu.gpr[a0] = kData;
    program(rig, [](Asm& a) {
        a.lv_s(Asm::S(3, 2, 1), 8, a0);
        a.sv_s(Asm::S(3, 2, 1), 0x100, a0);
        a.lv_q(Asm::C(1, 2), 16, a0);
        a.lv_q(Asm::R(2, 3), 32, a0);
        a.sv_q(Asm::R(1, 1), 0x110, a0);
        a.mfv(t0, Asm::S(1, 2, 3));
        a.li(t1, 0x3F800000);
        a.mtv(t1, Asm::S(4, 1, 2));
        a.mfv(t2, 128 + vfpuctrl::cc);
        a.li(t1, 0x15);
        a.mtv(t1, 128 + vfpuctrl::cc);
        a.mfv(t3, 128 + vfpuctrl::cc);
    });
    CHECK(rig.cpu.vfpu.v[Asm::S(3, 2, 1)] == 102);
    CHECK(rig.mem32(kData + 0x100) == 102);
    for (int i = 0; i < 4; i++) {
        CHECK(rig.cpu.vfpu.v[Asm::S(1, 2, i)] == static_cast<std::uint32_t>(104 + i));  // a column
        CHECK(rig.cpu.vfpu.v[Asm::S(2, i, 3)] == static_cast<std::uint32_t>(108 + i));  // a row
    }
    CHECK(rig.mem32(kData + 0x110 + 8) == rig.cpu.vfpu.v[Asm::S(1, 2, 1)]);  // element 2 of row 1
    CHECK(rig.cpu.gpr[t0] == 107);
    CHECK(rig.cpu.vfpu.v[Asm::S(4, 1, 2)] == 0x3F800000);
    CHECK(rig.cpu.gpr[t2] == 0x3F && rig.cpu.gpr[t3] == 0x15);

    // The halves of an unaligned quad, at each of the four word offsets.
    for (int off = 0; off < 4; off++) {
        Rig r;
        for (int i = 0; i < 12; i++)
            r.poke(kData + 4 * i, 100 + i);
        r.cpu.gpr[a0] = kData + 16 + 4 * off;  // the unaligned quad's address
        r.column(5, 0, 1, 2, 3, 4);
        program(r, [](Asm& a) {
            a.lvr_q(Asm::C(0, 0), 0, a0);
            a.lvl_q(Asm::C(0, 0), 12, a0);
            a.svr_q(Asm::C(5, 0), 64, a0);
            a.svl_q(Asm::C(5, 0), 64 + 12, a0);
        });
        for (int i = 0; i < 4; i++) {
            CHECK(r.cpu.vfpu.v[Asm::S(0, 0, i)] == static_cast<std::uint32_t>(104 + off + i));
            CHECK(r.mem32(kData + 16 + 4 * off + 64 + 4 * i) == std::bit_cast<std::uint32_t>(float(i + 1)));
        }
        CHECK(r.mem32(kData + 16 + 4 * off + 60) == 0 && r.mem32(kData + 16 + 4 * off + 80) == 0);
    }
    // A quad's address is a multiple of 16; CU2 guards the unit.
    for (bool usable : {true, false}) {
        Rig r;
        Asm h(kVector);
        h.mfc0(s0, c0::cause);
        h.halt();
        CHECK(r.bus.write_block(kVector & 0x1FFFFFFF, h.bytes()));
        r.cpu.gpr[a0] = kData + 4;
        if (!usable)
            r.cpu.cop0[c0::status] = 0;
        program(r, [](Asm& a) { a.lv_q(Asm::C(0, 0), 0, a0); });
        CHECK((r.cpu.gpr[s0] >> 2 & 31) == (usable ? excode::address_load : excode::unusable));
        CHECK((r.cpu.gpr[s0] >> 28 & 3) == (usable ? 0u : 2u));
    }
}

TEST(vfpu_arithmetic) {
    Rig rig;
    rig.column(0, 0, 8, 6, -4, 9);
    rig.column(0, 1, 2, -3, 4, 0.5f);
    program(rig, [](Asm& a) {
        const int s = Asm::C(0, 0);
        const int t = Asm::C(0, 1);
        a.v3(vadd, 4, Asm::C(1, 0), s, t);
        a.v3(vsub, 4, Asm::C(1, 1), s, t);
        a.v3(vmul, 4, Asm::C(1, 2), s, t);
        a.v3(vdiv, 4, Asm::C(1, 3), s, t);
        a.v3(vmin, 4, Asm::C(2, 0), s, t);
        a.v3(vmax, 4, Asm::C(2, 1), s, t);
        a.v3(vsge, 4, Asm::C(2, 2), s, t);
        a.v3(vslt, 4, Asm::C(2, 3), s, t);
        a.v3(vscmp, 4, Asm::C(3, 0), s, t);
        a.v3(vscl, 4, Asm::C(3, 1), s, Asm::S(0, 1, 0));
        a.v3(vdot, 4, Asm::S(3, 2, 0), s, t);
        a.v3(vdot, 3, Asm::S(3, 2, 1), s, t);
        a.v3(vhdp, 4, Asm::S(3, 2, 2), s, t);
        a.v3(vdet, 2, Asm::S(3, 2, 3), s, t);
        a.v3(vcrs, 3, Asm::C(3, 3), s, t);
        a.v3(vcrsp, 3, Asm::C(4, 0), s, t);
    });
    CHECK(rig.column_is(1, 0, {10, 3, 0, 9.5f}));
    CHECK(rig.column_is(1, 1, {6, 9, -8, 8.5f}));
    CHECK(rig.column_is(1, 2, {16, -18, -16, 4.5f}));
    CHECK(rig.column_is(1, 3, {4, -2, -1, 18}));
    CHECK(rig.column_is(2, 0, {2, -3, -4, 0.5f}));
    CHECK(rig.column_is(2, 1, {8, 6, 4, 9}));
    CHECK(rig.column_is(2, 2, {1, 1, 0, 1}));
    CHECK(rig.column_is(2, 3, {0, 0, 1, 0}));
    CHECK(rig.column_is(3, 0, {1, 1, -1, 1}));
    CHECK(rig.column_is(3, 1, {16, 12, -8, 18}));
    CHECK(rig.column_is(3, 2, {16 - 18 - 16 + 4.5f, 16 - 18 - 16, 16 - 18 - 16 + 0.5f, 8 * -3 - 6 * 2}));
    CHECK(rig.column_is(3, 3, {6 * 4, -4 * 2, 8 * -3}));
    CHECK(rig.column_is(4, 0, {6 * 4 - -4 * -3, -4 * 2 - 8 * 4, 8 * -3 - 6 * 2}));

    // One operand.
    Rig one;
    one.column(0, 0, -2, 0.25f, 3, -0.5f);
    program(one, [](Asm& a) {
        const int s = Asm::C(0, 0);
        a.v2(vabs, 4, Asm::C(1, 0), s);
        a.v2(vneg, 4, Asm::C(1, 1), s);
        a.v2(vsat0, 4, Asm::C(1, 2), s);
        a.v2(vsat1, 4, Asm::C(1, 3), s);
        a.v2(vocp, 4, Asm::C(2, 0), s);
        a.v2(vsgn, 4, Asm::C(2, 1), s);
        a.v2(vfad, 4, Asm::S(2, 2, 0), s);
        a.v2(vavg, 4, Asm::S(2, 2, 1), s);
        a.v2(vsocp, 2, Asm::C(2, 3), s);
        a.v1(vzero, 4, Asm::C(3, 0));
        a.v1(vone, 3, Asm::C(3, 1));
        a.v1(vidt, 4, Asm::C(3, 2));
        a.v2(vbfy1, 4, Asm::C(4, 0), s);
        a.v2(vbfy2, 4, Asm::C(4, 1), s);
        a.v2(vsrt1, 4, Asm::C(5, 0), s);
        a.v2(vsrt2, 4, Asm::C(5, 1), s);
        a.v2(vsrt3, 4, Asm::C(5, 2), s);
        a.v2(vsrt4, 4, Asm::C(5, 3), s);
    });
    CHECK(one.column_is(1, 0, {2, 0.25f, 3, 0.5f}));
    CHECK(one.column_is(1, 1, {2, -0.25f, -3, 0.5f}));
    CHECK(one.column_is(1, 2, {0, 0.25f, 1, 0}));
    CHECK(one.column_is(1, 3, {-1, 0.25f, 1, -0.5f}));
    CHECK(one.column_is(2, 0, {3, 0.75f, -2, 1.5f}));
    CHECK(one.column_is(2, 1, {-1, 1, 1, -1}));
    CHECK(one.column_is(2, 2, {0.75f, 0.1875f}));
    CHECK(one.column_is(2, 3, {1, 0, 0.75f, 0.25f}));
    CHECK(one.column_is(3, 0, {0, 0, 0, 0}));
    CHECK(one.column_is(3, 1, {1, 1, 1, 0}));
    CHECK(one.column_is(3, 2, {0, 0, 1, 0}));  // the name's column says where the 1 is
    CHECK(one.column_is(4, 0, {-1.75f, -2.25f, 2.5f, 3.5f}));
    CHECK(one.column_is(4, 1, {1, -0.25f, -5, 0.75f}));
    CHECK(one.column_is(5, 0, {-2, 0.25f, -0.5f, 3}));
    CHECK(one.column_is(5, 1, {-2, 0.25f, 3, -0.5f}));
    CHECK(one.column_is(5, 2, {0.25f, -2, 3, -0.5f}));
    CHECK(one.column_is(5, 3, {-0.5f, 3, 0.25f, -2}));
}

// Prefix fields, element by element.
constexpr std::uint32_t swizzle(int x, int y, int z, int w) { return x | y << 2 | z << 4 | w << 6; }
constexpr std::uint32_t absolute(int i) { return 1u << (8 + i); }
constexpr std::uint32_t constant(int i) { return 1u << (12 + i); }
constexpr std::uint32_t negate(int i) { return 1u << (16 + i); }

TEST(vfpu_prefixes) {
    Rig rig;
    rig.column(0, 0, 1, -2, 3, -4);
    rig.column(0, 1, 10, 20, 30, 40);
    rig.cpu.gpr[a0] = kData;
    program(rig, [](Asm& a) {
        const int s = Asm::C(0, 0);
        const int t = Asm::C(0, 1);
        const int zeroes = Asm::C(7, 0);
        a.vpfxs(swizzle(3, 2, 1, 0));
        a.v2(vmov, 4, Asm::C(1, 0), s);
        a.v2(vmov, 4, Asm::C(1, 1), s);  // the prefix is gone
        a.vpfxs(swizzle(0, 1, 2, 3) | absolute(1) | negate(2) | negate(3));
        a.v2(vmov, 4, Asm::C(1, 2), s);
        a.vpfxt(swizzle(1, 1, 1, 1) | negate(0));
        a.v3(vadd, 4, Asm::C(1, 3), zeroes, t);
        // The constants: by the swizzle field, and four more with the abs bit.
        a.vpfxs(swizzle(0, 1, 2, 3) | constant(0) | constant(1) | constant(2) | constant(3));
        a.v2(vmov, 4, Asm::C(2, 0), s);
        a.vpfxs(swizzle(0, 1, 2, 3) | constant(0) | constant(1) | constant(2) | constant(3) | absolute(0) |
                absolute(1) | absolute(2) | absolute(3) | negate(3));
        a.v2(vmov, 4, Asm::C(2, 1), s);
        // Saturation to 0..1 and -1..1, and a mask.
        a.vpfxd(1 | 3 << 2 | 1 << (8 + 2));
        a.v2(vmov, 4, Asm::C(2, 2), s);
        a.v2(vmov, 4, Asm::C(2, 3), s);
        a.vpfxd(1);
        a.v3(vdot, 4, Asm::S(3, 0, 0), s, s);
        // A prefix set through its control register.
        a.li(t0, swizzle(2, 2, 2, 2));
        a.mtv(t0, 128 + vfpuctrl::spfx);
        a.v2(vmov, 4, Asm::C(3, 1), s);
        a.mfv(t1, 128 + vfpuctrl::spfx);
        // A load between a prefix and its instruction leaves the prefix.
        a.vpfxs(swizzle(1, 0, 2, 3));
        a.lv_s(Asm::S(6, 0, 0), 0, a0);
        a.v2(vmov, 4, Asm::C(3, 2), s);
    });
    CHECK(rig.column_is(1, 0, {-4, 3, -2, 1}));
    CHECK(rig.column_is(1, 1, {1, -2, 3, -4}));
    CHECK(rig.column_is(1, 2, {1, 2, -3, 4}));
    CHECK(rig.column_is(1, 3, {-20, 20, 20, 20}));
    CHECK(rig.column_is(2, 0, {0, 1, 2, 0.5f}));
    CHECK(rig.column_is(2, 1, {3, 1.0f / 3, 0.25f, -1.0f / 6}));
    CHECK(rig.column_is(2, 2, {1, -1, 0, -4}));
    CHECK(rig.column_is(2, 3, {1, -2, 3, -4}));
    CHECK(rig.f(Asm::S(3, 0, 0)) == 1);
    CHECK(rig.column_is(3, 1, {3, 3, 3, 3}));
    CHECK(rig.cpu.gpr[t1] == 0xE4);
    CHECK(rig.column_is(3, 2, {-2, 1, 3, -4}));
}

TEST(vfpu_compare_and_move) {
    Rig rig;
    rig.column(0, 0, 1, 5, 3, std::bit_cast<float>(0x7FC00000u));
    rig.column(0, 1, 2, 4, 3, 0);
    rig.column(1, 0, 9, 9, 9, 9);
    rig.column(1, 1, 9, 9, 9, 9);
    rig.column(1, 2, 9, 9, 9, 9);
    rig.column(1, 3, 9, 9, 9, 9);
    program(rig, [](Asm& a) {
        const int s = Asm::C(0, 0);
        const int t = Asm::C(0, 1);
        a.v3(vcmp, 4, 2, s, t);  // less
        a.mfv(t0, 128 + vfpuctrl::cc);
        a.v2(vcmovt | 6 << 16, 4, Asm::C(1, 0), s);  // element by element
        a.v2(vcmovf | 6 << 16, 4, Asm::C(1, 1), s);
        a.v2(vcmovt | 4 << 16, 4, Asm::C(1, 2), s);  // the whole vector, if any
        a.v2(vcmovt | 5 << 16, 4, Asm::C(1, 3), s);  // if all
        a.v3(vcmp, 2, 9, s, t);                      // is s not a number? two elements: the rest stays
        a.mfv(t1, 128 + vfpuctrl::cc);
        a.v3(vcmp, 4, 9, s, t);
        a.mfv(t2, 128 + vfpuctrl::cc);
        a.bvt(3, "one");
        a.addiu(v0, v0, 1);  // delay slot
        a.addiu(v0, v0, 100);
        a.label("one");
        a.bvf(3, "two");
        a.nop();
        a.addiu(v0, v0, 10);
        a.label("two");
        a.bvtl(0, "three");
        a.addiu(v0, v0, 100);  // skipped: element 0 is a number
        a.label("three");
        a.bvfl(0, "four");
        a.addiu(v0, v0, 1000);
        a.label("four");
    });
    CHECK(rig.cpu.gpr[t0] == (1u | 1u << 4));  // only element 0 is less: any, not all
    CHECK(rig.column_is(1, 0, {1, 9, 9, 9}));
    CHECK(rig.column_is(1, 1, {9, 5, 3}));
    CHECK(rig.column_is(1, 2, {1, 5, 3}));
    CHECK(rig.column_is(1, 3, {9, 9, 9, 9}));
    CHECK(rig.cpu.gpr[t1] == 0);
    CHECK(rig.cpu.gpr[t2] == (1u << 3 | 1u << 4));
    CHECK(rig.cpu.gpr[v0] == 1011);

    // Each condition on one pair of numbers: the low bit of cc.
    const float values[] = {-1, 0, 2, std::numeric_limits<float>::infinity(), std::bit_cast<float>(0x7FC00000u)};
    for (float x : values) {
        for (float y : values) {
            const bool expected[16] = {false,  x == y,         x < y,          x <= y,
                                       true,   x != y,         x >= y,         x > y,
                                       x == 0, std::isnan(x),  std::isinf(x),  !std::isfinite(x),
                                       x != 0, !std::isnan(x), !std::isinf(x), std::isfinite(x)};
            for (int cond = 0; cond < 16; cond++) {
                Rig r;
                r.set(Asm::S(0, 0, 0), x);
                r.set(Asm::S(0, 1, 0), y);
                program(r, [cond](Asm& a) { a.v3(vcmp, 1, cond, Asm::S(0, 0, 0), Asm::S(0, 1, 0)); });
                CHECK((r.cpu.vfpu.ctrl[vfpuctrl::cc] & 1) == std::uint32_t{expected[cond]});
            }
        }
    }
}

TEST(vfpu_conversions) {
    Rig rig;
    rig.column(0, 0, 2.5f, -2.5f, 3e9f, -0.75f);
    program(rig, [](Asm& a) {
        const int s = Asm::C(0, 0);
        a.v2(vf2in, 4, Asm::C(1, 0), s);
        a.v2(vf2iz, 4, Asm::C(1, 1), s);
        a.v2(vf2iu, 4, Asm::C(1, 2), s);
        a.v2(vf2id, 4, Asm::C(1, 3), s);
        a.v2(vf2iz | 2 << 16, 4, Asm::C(2, 0), s);  // times 4
        a.v2(vi2f | 2 << 16, 4, Asm::C(2, 1), Asm::C(2, 0));
        a.viim(Asm::S(3, 0, 0), -5);
        a.vfim(Asm::S(3, 0, 1), 0xC100);  // -2.5 as a half
        a.vfim(Asm::S(3, 0, 2), 0x7C00);
        a.vfim(Asm::S(3, 0, 3), 0x0001);
    });
    const auto ints = [&](int column, std::int64_t x, std::int64_t y, std::int64_t z, std::int64_t w) {
        const std::int64_t expected[4] = {x, y, z, w};
        for (int i = 0; i < 4; i++) {
            if (rig.cpu.vfpu.v[Asm::S(1, column, i)] != static_cast<std::uint32_t>(expected[i]))
                return false;
        }
        return true;
    };
    CHECK(ints(0, 2, -2, 0x7FFFFFFF, -1));
    CHECK(ints(1, 2, -2, 0x7FFFFFFF, 0));
    CHECK(ints(2, 3, -2, 0x7FFFFFFF, 0));
    CHECK(ints(3, 2, -3, 0x7FFFFFFF, -1));
    CHECK(rig.column_is(2, 1, {2.5f, -2.5f, 536870912.0f, -0.75f}));
    CHECK(rig.column_is(3, 0, {-5, -2.5f, std::numeric_limits<float>::infinity(), 0x1p-24f}));

    // Halves, bytes and colours.
    Rig pack;
    pack.cpu.vfpu.v[Asm::S(0, 0, 0)] = 0xC1003C00;  // halves 1.0 and -2.5
    pack.cpu.vfpu.v[Asm::S(0, 1, 0)] = 0x80FF7F01;
    const std::uint32_t wide[4] = {0x7FFFFFFF, 0x80000000, 0x12345678, 0x01000000};
    const std::uint32_t colours[4] = {0xFF0000FF, 0x0000FF00, 0x80808080, 0x00FF0000};
    for (int i = 0; i < 4; i++) {
        pack.cpu.vfpu.v[Asm::S(0, 2, i)] = wide[i];
        pack.cpu.vfpu.v[Asm::S(0, 3, i)] = colours[i];
    }
    program(pack, [](Asm& a) {
        a.v2(vh2f, 1, Asm::C(1, 0), Asm::S(0, 0, 0));
        a.v2(vf2h, 2, Asm::S(1, 1, 0), Asm::C(1, 0));
        a.v2(vuc2i, 1, Asm::C(2, 0), Asm::S(0, 1, 0));
        a.v2(vc2i, 1, Asm::C(2, 1), Asm::S(0, 1, 0));
        a.v2(vus2i, 1, Asm::C(2, 2), Asm::S(0, 1, 0));
        a.v2(vs2i, 1, Asm::C(2, 3), Asm::S(0, 1, 0));
        a.v2(vi2uc, 4, Asm::S(3, 0, 0), Asm::C(0, 2));
        a.v2(vi2c, 4, Asm::S(3, 0, 1), Asm::C(0, 2));
        a.v2(vi2us, 4, Asm::C(3, 1), Asm::C(0, 2));
        a.v2(vi2s, 4, Asm::C(3, 2), Asm::C(0, 2));
        a.v2(vt4444, 4, Asm::C(4, 0), Asm::C(0, 3));
        a.v2(vt5551, 4, Asm::C(4, 1), Asm::C(0, 3));
        a.v2(vt5650, 4, Asm::C(4, 2), Asm::C(0, 3));
    });
    const auto word = [&](int m, int c, int r) { return pack.cpu.vfpu.v[Asm::S(m, c, r)]; };
    CHECK(pack.column_is(1, 0, {1.0f, -2.5f}));
    CHECK(word(1, 1, 0) == 0xC1003C00);
    CHECK(word(2, 0, 0) == 0x00808080 && word(2, 0, 2) == 0x7FFFFFFF && word(2, 0, 3) == 0x40404040);
    CHECK(word(2, 1, 0) == 0x01000000 && word(2, 1, 1) == 0x7F000000 && word(2, 1, 3) == 0x80000000);
    CHECK(word(2, 2, 0) == 0x7F01u << 15 && word(2, 2, 1) == 0x80FFu << 15);
    CHECK(word(2, 3, 0) == 0x7F010000 && word(2, 3, 1) == 0x80FF0000);
    CHECK(word(3, 0, 0) == 0x022400FF && word(3, 0, 1) == 0x011280'7Fu);
    CHECK(word(3, 1, 0) == 0x0000FFFF && word(3, 1, 1) == 0x02002468);
    CHECK(word(3, 2, 0) == 0x80007FFF && word(3, 2, 1) == 0x01001234);
    CHECK(word(4, 0, 0) == 0x00F0F00F && word(4, 0, 1) == 0x0F008888);
    CHECK(word(4, 1, 0) == 0x03E0801F && word(4, 1, 1) == 0x7C00C210);
    CHECK(word(4, 2, 0) == 0x07E0001F && word(4, 2, 1) == 0xF8008410);
}

TEST(vfpu_matrices) {
    // vrot builds the rotation by a quarter turn times 1/3 and its inverse; their product
    // is the identity, and vtfm is the matrix times the vector. Both take the first matrix's columns, so it is
    // named by its transpose.
    Rig rig;
    rig.set(Asm::S(0, 0, 0), 1.0f / 3);
    rig.set(Asm::S(0, 0, 1), -1.0f / 3);
    rig.column(3, 0, 1, 2, 3, 4);
    program(rig, [](Asm& a) {
        // A rotation about z: column 0 is (c, s, 0, 0), column 1 is (-s, c, 0, 0).
        const auto rotation = [&a](int m, int angle) {
            a.v1(vmidt, 4, Asm::M(m));
            a.v2(vrot | (0 | 1 << 2) << 16, 4, Asm::C(m, 0), angle);       // cos at 0, sin at 1
            a.v2(vrot | (1 | 0 << 2 | 16) << 16, 4, Asm::C(m, 1), angle);  // cos at 1, -sin at 0
        };
        rotation(1, Asm::S(0, 0, 0));
        rotation(2, Asm::S(0, 0, 1));
        a.v3(vmmul, 4, Asm::M(4), Asm::E(1), Asm::M(2));
        a.v3(vtfm4, 4, Asm::C(5, 0), Asm::E(1), Asm::C(3, 0));
        a.v3(vtfm4, 3, Asm::C(5, 1), Asm::E(1), Asm::C(3, 0));  // homogeneous: w is 1
        a.v3(vtfm3, 3, Asm::C(5, 2), Asm::E(1), Asm::C(3, 0));
        a.v3(vtfm2, 2, Asm::C(5, 3), Asm::E(1), Asm::C(3, 0));
        a.v3(vtfm2, 1, Asm::C(6, 0), Asm::E(1), Asm::C(3, 0));
        a.v3(vtfm3, 2, Asm::C(6, 1), Asm::E(1), Asm::C(3, 0));
        a.v3(vtfm4, 4, Asm::C(6, 2), Asm::M(1), Asm::C(3, 0));  // by the transpose
        a.v3(vmmul, 4, Asm::M(7), Asm::M(1), Asm::M(1));
    });
    const auto c = static_cast<float>(std::cos(kPi / 6));
    const auto s = static_cast<float>(std::sin(kPi / 6));
    CHECK(rig.column_is(1, 0, {c, s, 0, 0}, 1e-7f));
    CHECK(rig.column_is(1, 1, {-s, c, 0, 0}, 1e-7f));
    CHECK(rig.column_is(1, 2, {0, 0, 1, 0}));
    for (int col = 0; col < 4; col++) {
        std::vector<float> unit(4, 0.0f);
        unit[col] = 1;
        CHECK(rig.column_is(4, col, unit, 1e-6f));
        CHECK(rig.column_is(7, col, unit, 1e-6f));
    }
    CHECK(rig.column_is(5, 0, {c * 1 - s * 2, s * 1 + c * 2, 3, 4}, 1e-6f));
    CHECK(rig.column_is(5, 1, {c * 1 - s * 2, s * 1 + c * 2, 3, 1}, 1e-6f));
    CHECK(rig.column_is(5, 2, {c * 1 - s * 2, s * 1 + c * 2, 3}, 1e-6f));
    CHECK(rig.column_is(5, 3, {c * 1 - s * 2, s * 1 + c * 2}, 1e-6f));
    CHECK(rig.column_is(6, 0, {c * 1 - s, s * 1 + c}, 1e-6f));  // (x, 1)
    CHECK(rig.column_is(6, 1, {c * 1 - s * 2, s * 1 + c * 2, 1}, 1e-6f));
    CHECK(rig.column_is(6, 2, {c * 1 + s * 2, -s * 1 + c * 2, 3, 4}, 1e-6f));

    Rig other;
    for (int col = 0; col < 4; col++)
        other.column(1, col, float(col), 1, 2, 3);
    other.set(Asm::S(0, 0, 0), 2);
    other.column(0, 1, 1, 2, 3, 4);  // a quaternion
    other.column(0, 2, 0, 0, 0, 1);  // and the one that changes nothing
    other.column(3, 2, 5, 5, 5);
    program(other, [](Asm& a) {
        a.v3(vmscl, 4, Asm::M(2), Asm::M(1), Asm::S(0, 0, 0));
        a.v1(vmzero, 3, Asm::M(3));
        a.v1(vmone, 2, Asm::M(4));
        a.v3(vcrsp, 4, Asm::C(5, 0), Asm::C(0, 1), Asm::C(0, 2));
        a.v3(vcrsp, 4, Asm::C(5, 1), Asm::C(0, 2), Asm::C(0, 1));
        a.v3(vcrsp, 4, Asm::C(5, 2), Asm::C(0, 1), Asm::C(0, 1));
    });
    for (int col = 0; col < 4; col++)
        CHECK(other.column_is(2, col, {float(col) * 2, 2, 4, 6}));
    CHECK(other.column_is(3, 2, {0, 0, 0}));
    CHECK(other.column_is(4, 0, {1, 1, 0}) && other.column_is(4, 1, {1, 1, 0}));
    CHECK(other.column_is(5, 0, {1, 2, 3, 4}) && other.column_is(5, 1, {1, 2, 3, 4}));
    CHECK(other.column_is(5, 2, {8, 16, 24, 16 - 1 - 4 - 9}));  // q times q
}

TEST(vfpu_functions) {
    const auto f = [](std::uint32_t op, float x) {
        Rig rig;
        rig.set(Asm::S(0, 0, 0), x);
        program(rig, [op](Asm& a) { a.v2(op, 1, Asm::S(1, 0, 0), Asm::S(0, 0, 0)); });
        return rig.f(Asm::S(1, 0, 0));
    };
    // Angles are in quarter turns, exact at whole ones.
    CHECK(f(vsin, 0) == 0 && f(vsin, 1) == 1 && f(vsin, 2) == 0 && f(vsin, 3) == -1 && f(vsin, 401) == 1);
    CHECK(f(vcos, 0) == 1 && f(vcos, 1) == 0 && f(vcos, 2) == -1 && f(vcos, -1) == 0);
    CHECK(f(vsin, 0.5f) == static_cast<float>(std::sin(kPi / 4)));
    CHECK(f(vnsin, 1) == -1);
    CHECK(f(vasin, 1) == 1 && f(vasin, 0.5f) == static_cast<float>(std::asin(0.5) * 2 / kPi));
    CHECK(f(vrcp, 3) == 1.0f / 3 && f(vnrcp, 4) == -0.25f);
    CHECK(f(vsqrt, 2) == std::sqrt(2.0f));
    CHECK(f(vrsq, 2) == static_cast<float>(1 / std::sqrt(2.0)));
    CHECK(f(vexp2, 10) == 1024 && f(vrexp2, 2) == 0.25f);
    CHECK(f(vlog2, 8) == 3 && f(vlog2, 3) == static_cast<float>(std::log2(3.0)));
    CHECK(std::isnan(f(vsqrt, -1)) && std::isnan(f(vsin, std::numeric_limits<float>::infinity())));

    Rig constants;
    program(constants, [](Asm& a) {
        const int which[] = {1, 2, 3, 5, 9, 10, 11, 15, 17, 19};
        for (int i = 0; i < 10; i++)
            a.v1(vcst | which[i] << 16, 1, Asm::S(i / 4, i % 4, 0));
        a.v1(vcst | 9 << 16, 4, Asm::C(3, 0));
    });
    const double expected[] = {
        3.4028234663852886e38, std::numbers::sqrt2, std::sqrt(0.5), 2 / kPi,         kPi,
        std::numbers::e,       std::numbers::log2e, 2 * kPi,        std::log10(2.0), std::numbers::sqrt3 / 2};
    for (int i = 0; i < 10; i++)
        CHECK(constants.f(Asm::S(i / 4, i % 4, 0)) == static_cast<float>(expected[i]));
    CHECK(constants.column_is(3, 0, {float(kPi), float(kPi), float(kPi), float(kPi)}));

    // Random numbers: ours. The same seed gives the same ones; the ranges hold.
    const auto draw = [](std::uint32_t seed) {
        Rig rig;
        rig.cpu.vfpu.v[0] = seed;
        program(rig, [](Asm& a) {
            a.v2(vrnds, 1, 0, Asm::S(0, 0, 0));
            a.v1(vrndi, 4, Asm::C(1, 0));
            a.v1(vrndi, 4, Asm::C(1, 1));
            a.v1(vrndf1, 4, Asm::C(1, 2));
            a.v1(vrndf2, 4, Asm::C(1, 3));
        });
        for (int i = 0; i < 4; i++) {
            const float one = rig.f(Asm::S(1, 2, i));
            const float two = rig.f(Asm::S(1, 3, i));
            CHECK(one >= 1 && one < 2 && two >= 2 && two < 4);
        }
        std::vector<std::uint32_t> out;
        for (int c = 0; c < 2; c++) {
            for (int r = 0; r < 4; r++)
                out.push_back(rig.cpu.vfpu.v[Asm::S(1, c, r)]);
        }
        return out;
    };
    CHECK(draw(5) == draw(5));
    CHECK(draw(5) != draw(6));
    CHECK(draw(5)[0] != draw(5)[1]);
}

// The same instructions with exact_vectors: which sum or product each is made of, and what differs from the other way.
TEST(vfpu_exact_instructions) {
    struct Exact : Rig {
        Exact() { cpu.exact_vectors(true); }
        void bits(int m, int c, std::vector<std::uint32_t> values) {
            for (std::size_t i = 0; i < values.size(); i++)
                cpu.vfpu.v[Asm::S(m, c, static_cast<int>(i))] = values[i];
        }
        std::uint32_t at(int m, int c, int r) const { return cpu.vfpu.v[Asm::S(m, c, r)]; }
        bool is(int m, int c, std::vector<std::uint32_t> values) const {
            for (std::size_t i = 0; i < values.size(); i++) {
                if (at(m, c, static_cast<int>(i)) != values[i])
                    return false;
            }
            return true;
        }
    };
    constexpr std::uint32_t kNan = 0x7F800001;
    constexpr std::uint32_t kMinus = 0x80000000;
    constexpr std::uint32_t kInfinity = 0x7F800000;
    // Whole numbers: every operation gives what it gives otherwise.
    Exact plain;
    Rig other;
    for (Rig* rig : {static_cast<Rig*>(&plain), &other}) {
        rig->column(0, 0, 1, 2, 3, 4);
        rig->column(0, 1, -5, 6, 7, -8);
        rig->column(0, 2, 9, -10, 11, 12);
        rig->column(0, 3, 2, 3, -4, 5);
        program(*rig, [](Asm& a) {
            const int s = Asm::C(0, 0);
            const int t = Asm::C(0, 1);
            a.v3(vadd, 4, Asm::C(1, 0), s, t);
            a.v3(vsub, 4, Asm::C(1, 1), s, t);
            a.v3(vmul, 4, Asm::C(1, 2), s, t);
            a.v3(vdiv, 4, Asm::C(1, 3), t, s);
            a.v3(vdot, 4, Asm::S(2, 0, 0), s, t);
            a.v3(vdot, 3, Asm::S(2, 0, 1), s, t);
            a.v3(vdot, 2, Asm::S(2, 0, 2), s, t);
            a.v3(vhdp, 4, Asm::S(2, 0, 3), s, t);
            a.v3(vhdp, 3, Asm::S(2, 1, 0), s, t);
            a.v3(vdet, 2, Asm::S(2, 1, 1), s, t);
            a.v2(vfad, 4, Asm::S(2, 1, 2), s);
            a.v2(vavg, 4, Asm::S(2, 1, 3), s);
            a.v2(vavg, 2, Asm::S(2, 2, 0), s);
            a.v2(vavg, 3, Asm::S(2, 2, 1), Asm::C(0, 0));
            a.v3(vscl, 4, Asm::C(2, 3), s, Asm::S(0, 3, 0));
            a.v3(vcrs, 3, Asm::C(3, 0), s, t);
            a.v3(vcrsp, 3, Asm::C(3, 1), s, t);
            a.v3(vcrsp, 4, Asm::C(3, 2), s, t);
            a.v2(vbfy1, 4, Asm::C(3, 3), s);
            a.v2(vbfy2, 4, Asm::C(4, 0), s);
            a.v2(vocp, 4, Asm::C(4, 1), s);
            a.v3(vtfm4, 4, Asm::C(4, 2), Asm::M(0), t);
            a.v3(vtfm4, 3, Asm::C(4, 3), Asm::M(0), t);
            a.v3(vmmul, 4, Asm::M(5), Asm::M(0), Asm::M(0));
            a.v3(vmmul, 3, Asm::M(6), Asm::M(0), Asm::M(0));
            a.v3(vmscl, 4, Asm::M(7), Asm::M(0), Asm::S(0, 0, 1));
        });
    }
    for (int i = 4; i < 128; i++) {
        if (plain.cpu.vfpu.v[i] != other.cpu.vfpu.v[i]) {
            throw TestFailure("register " + std::to_string(i) + ": " + std::to_string(plain.f(i)) + ", not " +
                              std::to_string(other.f(i)));
        }
    }

    Exact r;
    // A sum of products keeps two bits more, a product alone is rounded; a NaN is another one, denormals are nothing.
    r.bits(0, 0, {0x3F800001, 0, 0, 0});
    r.bits(0, 1, {0x3FC00000, 0, 0, 0});
    r.bits(0, 2, {kInfinity, 1, 0x00800000, 0xBF800000});
    r.bits(0, 3, {0, 0x4B000000, 0x3F000000, kInfinity});
    program(r, [](Asm& a) {
        a.v3(vdot, 4, Asm::S(1, 0, 0), Asm::C(0, 0), Asm::C(0, 1));
        a.v3(vmul, 1, Asm::S(1, 0, 1), Asm::S(0, 0, 0), Asm::S(0, 1, 0));
        a.v3(vmul, 4, Asm::C(1, 1), Asm::C(0, 2), Asm::C(0, 3));
        a.v3(vadd, 4, Asm::C(1, 2), Asm::C(0, 2), Asm::C(0, 2));
        // The three that turn the sign over do so whatever the prefix says.
        a.vpfxs(kVfpuSamePrefix | 1 << 16);
        a.v2(vnrcp, 1, Asm::S(2, 0, 0), Asm::S(0, 1, 0));
        a.v2(vnrcp, 1, Asm::S(2, 0, 1), Asm::S(0, 1, 0));
        a.vpfxs(kVfpuSamePrefix | 1 << 16);
        a.v2(vrexp2, 1, Asm::S(2, 0, 2), Asm::S(0, 1, 0));
        a.v2(vnsin, 1, Asm::S(2, 0, 3), Asm::S(0, 1, 0));
        a.vpfxs(kVfpuSamePrefix | 1 << 16);
        a.v2(vrcp, 1, Asm::S(2, 1, 0), Asm::S(0, 1, 0));
        a.v2(vrot | 4 << 16, 2, Asm::C(3, 0), Asm::S(0, 1, 0));         // cosine, sine
        a.v2(vrot | (16 | 4) << 16, 2, Asm::C(3, 1), Asm::S(0, 1, 0));  // and the sine turned over
    });
    CHECK(r.at(1, 0, 0) == 0x3FC00001 && r.at(1, 0, 1) == 0x3FC00002);
    CHECK(r.is(1, 1, {kNan, 0, 0, kInfinity | kMinus}));
    CHECK(r.is(1, 2, {kInfinity, 0, 0x01000000, 0xC0000000}));
    const std::uint32_t third = vfpu_exact::reciprocal(0x3FC00000);
    CHECK(third == 0x3F2AAAA8 &&
          r.is(2, 0, {third | kMinus, third | kMinus, vfpu_exact::power(0xBFC00000), vfpu_exact::sine(0xBFC00000)}));
    CHECK(r.at(2, 1, 0) == (third | kMinus));
    CHECK(r.is(3, 0, {vfpu_exact::cosine(0x3FC00000), vfpu_exact::sine(0x3FC00000)}));
    CHECK(r.is(3, 1, {vfpu_exact::cosine(0x3FC00000), vfpu_exact::sine(0xBFC00000)}));

    // Random numbers, the last element first, as a PSP gave them; the control registers keep twenty bits.
    Exact random;
    random.bits(0, 0, {0, 0x3F800000, 0xFFFFFFFF});
    CHECK(random.cpu.vfpu.ctrl[vfpuctrl::rcx0] == 0x3F800001 && random.cpu.vfpu.ctrl[vfpuctrl::rcx0 + 7] == 0x3F800000);
    program(random, [](Asm& a) {
        a.v2(vrnds, 1, 0, Asm::S(0, 0, 0));
        a.v1(vrndi, 4, Asm::C(1, 0));
        a.v1(vrndi, 4, Asm::C(1, 1));
        a.v2(vrnds, 1, 0, Asm::S(0, 0, 1));
        a.v1(vrndi, 4, Asm::C(1, 2));
        a.v1(vrndf1, 4, Asm::C(1, 2));
        a.v2(vrnds, 1, 0, Asm::S(0, 0, 1));
        a.v1(vrndi, 4, Asm::C(1, 3));
        a.v1(vrndf2, 4, Asm::C(1, 3));
        a.word(vmtvc | Asm::S(0, 0, 2) << 8 | (128 + vfpuctrl::rcx0 + 1));
    });
    CHECK(random.is(1, 0, {0xC35937CC, 0x1C5983F7, 0x00010DCE, 0x00000001}));
    CHECK(random.is(1, 1, {0x63132A58, 0xE3CC94B3, 0xE723057A, 0x2E130A5D}));
    CHECK(random.is(1, 2, {0x3FE87BF7, 0x3FD01414, 0x3FC63FBF, 0x3FF0ECE5}));
    CHECK(random.is(1, 3, {0x40687BF7, 0x40501414, 0x40463FBF, 0x4070ECE5}));
    CHECK(random.cpu.vfpu.ctrl[vfpuctrl::rcx0 + 1] == 0x3F8FFFFF);
    random.cpu.reset();
    CHECK(random.cpu.vfpu.ctrl[vfpuctrl::rcx0 + 3] == 0x3F800008);
}

TEST(vfpu_control_and_stops) {
    Rig rig;
    rig.cpu.vfpu.ctrl[vfpuctrl::cc] = 0x2A;
    rig.cpu.vfpu.v[Asm::S(0, 0, 1)] = 77;
    program(rig, [](Asm& a) {
        a.v1(vmfvc | (128 + vfpuctrl::cc) << 8, 1, Asm::S(0, 0, 0));
        a.word(vmtvc | Asm::S(0, 0, 1) << 8 | (128 + vfpuctrl::rcx0));
        a.word(0xFFFF0000);  // vnop
        a.word(0xFFFF0320);  // vsync
        a.word(0xFFFF040D);  // vflush
        a.mfv(zero, 255);    // and the wait behind them
    });
    CHECK(rig.cpu.vfpu.v[Asm::S(0, 0, 0)] == 0x2A);
    CHECK(rig.cpu.vfpu.ctrl[vfpuctrl::rcx0] == 77);

    const std::uint32_t named[] = {vsbn, vsbz, vlgb, vwbn};
    for (std::uint32_t op : named)
        CHECK(stops([op](Asm& a) { a.v3(op, 1, 0, 0, 0); }));
    CHECK(stops([](Asm& a) {
        a.vpfxs(0);
        a.v1(vmzero, 4, Asm::M(0));
    }));
    CHECK(stops([](Asm& a) {
        a.vpfxd(1);
        a.v3(vmmul, 4, Asm::M(0), Asm::M(1), Asm::M(2));
    }));
    CHECK(stops([](Asm& a) {
        a.vpfxs(swizzle(3, 0, 0, 0));
        a.v2(vmov, 2, 0, 0);
    }));  // outside the vector
    CHECK(stops([](Asm& a) {
        a.vpfxd(1);
        a.v2(vf2iz, 1, 0, 0);
    }));
    CHECK(stops([](Asm& a) { a.v1(vcst | 25 << 16, 1, 0); }));
    CHECK(stops([](Asm& a) { a.v3(vtfm2, 4, 0, 0, 0); }));  // no such size
    CHECK(stops([](Asm& a) { a.v3(vcrsp, 2, 0, 0, 0); }));
    CHECK(stops([](Asm& a) { a.v2(vh2f, 4, 0, 0); }));
    CHECK(stops([](Asm& a) { a.mfv(t0, 200); }));
    CHECK(stops([](Asm& a) { a.mfv(t0, 255); }));
}

}  // namespace

}  // namespace vitaemu
