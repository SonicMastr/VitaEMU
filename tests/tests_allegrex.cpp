// Allegrex tests: small programs of ours, assembled by allegrex_asm.h, run on the interpreter.
#include <bit>
#include <format>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "allegrex_asm.h"
#include "core/bus.h"
#include "core/diagnostics.h"
#include "cpu/allegrex/allegrex.h"
#include "test_util.h"

namespace vitaemu {

using namespace allegrexasm;

namespace {

constexpr std::uint32_t kMain = 0x88000000, kVector = 0x88070000, kData = 0x88080000, kDevice = 0xBC100000;

// Offset 0: reads give `value`; a write of 1 ends the run, any other write lowers that line.
struct TestDevice : Device {
    Allegrex* cpu = nullptr;
    std::uint32_t value = 0;
    const char* name() const override { return "test device"; }
    std::uint32_t read(Addr offset, unsigned /*size*/) override {
        if (offset == 0)
            return value;
        throw UnmappedOffset("test device", offset);
    }
    void write(Addr offset, unsigned /*size*/, std::uint32_t v) override {
        if (offset == 0 && v == 1) {
            cpu->end_run();
        } else if (offset == 0) {
            cpu->set_irq(v - 2, false);
        } else {
            throw UnmappedOffset("test device", offset);
        }
    }
};

struct Rig {
    Bus bus;
    Diagnostics diag;
    std::shared_ptr<Ram> ram = std::make_shared<Ram>(0x100000);
    std::shared_ptr<TestDevice> dev = std::make_shared<TestDevice>();
    Allegrex cpu{bus, diag};

    Rig() {
        bus.map_ram(0x08000000, ram, 0, 0x100000, "main");
        bus.map_ram(0x00010000, std::make_shared<Ram>(0x4000), 0, 0x4000, "scratchpad");
        dev->cpu = &cpu;
        bus.map_device(0x1C100000, 0x100, dev);
        bus.set_observer(&diag);
        cpu.reset();
        cpu.set_pc(kMain);
        cpu.cop0[c0::status] = c0status::cu0 | c0status::cu1 | c0status::cu2;
        cpu.cop0[c0::ebase] = kVector;
    }
    Rig(const Rig&) = delete;
    Rig& operator=(const Rig&) = delete;
    Rig(Rig&&) = delete;
    Rig& operator=(Rig&&) = delete;
    ~Rig() = default;

    void load(const Asm& a, std::uint32_t base = kMain) { CHECK(bus.write_block(base & 0x1FFFFFFF, a.bytes())); }
    std::uint32_t mem32(std::uint32_t addr) {
        std::uint32_t v = 0;
        CHECK(bus.read(addr & 0x1FFFFFFF, 4, v));
        return v;
    }
    void poke(std::uint32_t addr, std::uint32_t v) { CHECK(bus.write(addr & 0x1FFFFFFF, 4, v)); }
    void run_to_halt() {
        const RunResult result = cpu.run(100000);
        if (diag.stopped())
            throw TestFailure("stopped: " + diag.report().kind + ": " + diag.report().detail);
        CHECK(result.reason == StopReason::Sleep);
    }
};

// Assembles what `body` writes, adds a halt and runs it.
template <typename F>
void program(Rig& rig, const F& body) {
    Asm a(kMain);
    body(a);
    a.halt();
    rig.load(a);
    rig.cpu.set_pc(kMain);
    rig.run_to_halt();
}

// The registers after one instruction on two values: rs = a0, rt = a1, result in v0.
template <typename F>
std::uint32_t one(std::uint32_t x, std::uint32_t y, const F& instruction) {
    Rig rig;
    rig.cpu.gpr[a0] = x;
    rig.cpu.gpr[a1] = y;
    program(rig, instruction);
    return rig.cpu.gpr[v0];
}

// ---------------------------------------------------------------- the table

TEST(allegrex_decode_table) {
    const auto table = allegrex_table();
    CHECK(table.size() > 100);
    std::mt19937 random(1);
    for (const AllegrexInsn& row : table) {
        CHECK((row.match & ~row.mask) == 0);
        for (const AllegrexInsn& other : table) {
            if (&other != &row && ((row.match ^ other.match) & row.mask & other.mask) == 0)
                throw TestFailure(std::format("overlap: {} and {}", row.name, other.name));
        }
        // The bits that the table leaves free: none of them, all of them, then any
        const auto free_bits = [&](int k) -> std::uint32_t {
            if (k == 0)
                return 0;
            return k == 1 ? ~row.mask : random() & ~row.mask;
        };
        for (int k = 0; k < 200; k++) {
            const std::uint32_t word = row.match | free_bits(k);
            if (allegrex_decode(word) != &row)
                throw TestFailure(std::format("decodes wrong: {}", row.name));
        }
    }
    unsigned refused = 0;
    for (int k = 0; k < 200000; k++) {
        const std::uint32_t word = random();
        const AllegrexInsn* expected = nullptr;
        for (const AllegrexInsn& row : table) {
            if ((word & row.mask) == row.match)
                expected = &row;
        }
        CHECK(allegrex_decode(word) == expected);
        refused += !expected;
    }
    CHECK(refused > 1000);
    // Fields that must be zero are part of the instruction.
    CHECK(!allegrex_decode(0x00400000));  // sll with rs = 2
    CHECK(!allegrex_decode(0x42000019));  // eret with junk
    CHECK(!allegrex_decode(0x00000001));  // no SPECIAL 1
    CHECK(!allegrex_decode(0x70000001));  // MIPS32's maddu is not the Allegrex's
}

// ---------------------------------------------------------------- integer

TEST(allegrex_arithmetic) {
    CHECK(one(7, 9, [](Asm& a) { a.addu(v0, a0, a1); }) == 16);
    CHECK(one(7, 9, [](Asm& a) { a.subu(v0, a0, a1); }) == 0xFFFFFFFE);
    CHECK(one(0xF0F0, 0xFF00, [](Asm& a) { a.and_(v0, a0, a1); }) == 0xF000);
    CHECK(one(0xF0F0, 0xFF00, [](Asm& a) { a.or_(v0, a0, a1); }) == 0xFFF0);
    CHECK(one(0xF0F0, 0xFF00, [](Asm& a) { a.xor_(v0, a0, a1); }) == 0x0FF0);
    CHECK(one(0xF0F0, 0xFF00, [](Asm& a) { a.nor(v0, a0, a1); }) == 0xFFFF000F);
    CHECK(one(0xFFFFFFFF, 1, [](Asm& a) { a.slt(v0, a0, a1); }) == 1);
    CHECK(one(0xFFFFFFFF, 1, [](Asm& a) { a.sltu(v0, a0, a1); }) == 0);
    CHECK(one(0xFFFFFFFF, 1, [](Asm& a) { a.max(v0, a0, a1); }) == 1);
    CHECK(one(0xFFFFFFFF, 1, [](Asm& a) { a.min(v0, a0, a1); }) == 0xFFFFFFFF);
    CHECK(one(10, 0, [](Asm& a) { a.addiu(v0, a0, -11); }) == 0xFFFFFFFF);
    CHECK(one(10, 0, [](Asm& a) { a.addi(v0, a0, -11); }) == 0xFFFFFFFF);
    CHECK(one(0xFFFFFFFE, 0, [](Asm& a) { a.slti(v0, a0, -1); }) == 1);
    CHECK(one(5, 0, [](Asm& a) { a.sltiu(v0, a0, -1); }) == 1);  // the immediate is extended, then unsigned
    CHECK(one(0xFFFFFFFF, 0, [](Asm& a) { a.andi(v0, a0, 0x8000); }) == 0x8000);
    CHECK(one(1, 0, [](Asm& a) { a.ori(v0, a0, 0x8000); }) == 0x8001);
    CHECK(one(0xFFFF, 0, [](Asm& a) { a.xori(v0, a0, 0x8000); }) == 0x7FFF);
    CHECK(one(0, 0, [](Asm& a) { a.lui(v0, 0x8765); }) == 0x87650000);
    CHECK(one(3, 4, [](Asm& a) {
              a.addu(zero, a0, a1);
              a.move(v0, zero);
          }) == 0);
    CHECK(one(5, 0, [](Asm& a) {
              a.move(v0, a1);
              a.movz(v0, a0, a1);
          }) == 5);
    CHECK(one(5, 1, [](Asm& a) {
              a.move(v0, a1);
              a.movz(v0, a0, a1);
          }) == 1);
    CHECK(one(5, 1, [](Asm& a) { a.movn(v0, a0, a1); }) == 5);
    CHECK(one(5, 0, [](Asm& a) { a.movn(v0, a0, a1); }) == 0);
    CHECK(one(0x00010000, 0, [](Asm& a) { a.clz(v0, a0); }) == 15);
    CHECK(one(0, 0, [](Asm& a) { a.clz(v0, a0); }) == 32);
    CHECK(one(0xFFF00000, 0, [](Asm& a) { a.clo(v0, a0); }) == 12);
    CHECK(one(0xFFFFFFFF, 0, [](Asm& a) { a.clo(v0, a0); }) == 32);
}

TEST(allegrex_shifts_and_fields) {
    CHECK(one(0, 0x80000001, [](Asm& a) { a.sll(v0, a1, 4); }) == 0x10);
    CHECK(one(0, 0x80000010, [](Asm& a) { a.srl(v0, a1, 4); }) == 0x08000001);
    CHECK(one(0, 0x80000010, [](Asm& a) { a.sra(v0, a1, 4); }) == 0xF8000001);
    CHECK(one(0, 0x12345678, [](Asm& a) { a.rotr(v0, a1, 8); }) == 0x78123456);
    CHECK(one(36, 0x80000001, [](Asm& a) { a.sllv(v0, a1, a0); }) == 0x10);  // only five bits of rs
    CHECK(one(4, 0x80000010, [](Asm& a) { a.srlv(v0, a1, a0); }) == 0x08000001);
    CHECK(one(4, 0x80000010, [](Asm& a) { a.srav(v0, a1, a0); }) == 0xF8000001);
    CHECK(one(40, 0x12345678, [](Asm& a) { a.rotrv(v0, a1, a0); }) == 0x78123456);
    CHECK(one(0, 0x12345678, [](Asm& a) { a.rotr(v0, a1, 0); }) == 0x12345678);
    CHECK(one(0xABCD1234, 0, [](Asm& a) { a.ext(v0, a0, 8, 12); }) == 0xD12);
    CHECK(one(0xABCD1234, 0, [](Asm& a) { a.ext(v0, a0, 0, 32); }) == 0xABCD1234);
    CHECK(one(0xABCD1234, 0, [](Asm& a) { a.ext(v0, a0, 31, 1); }) == 1);
    CHECK(one(0xFFFFFF05, 0x11223344, [](Asm& a) {
              a.move(v0, a1);
              a.ins(v0, a0, 8, 8);
          }) == 0x11220544);
    CHECK(one(0xCAFEBABE, 0x11223344, [](Asm& a) {
              a.move(v0, a1);
              a.ins(v0, a0, 0, 32);
          }) == 0xCAFEBABE);
    CHECK(one(1, 0, [](Asm& a) { a.ins(v0, a0, 31, 1); }) == 0x80000000);
    CHECK(one(0, 0x11223344, [](Asm& a) { a.wsbh(v0, a1); }) == 0x22114433);
    CHECK(one(0, 0x11223344, [](Asm& a) { a.wsbw(v0, a1); }) == 0x44332211);
    CHECK(one(0, 0x80, [](Asm& a) { a.seb(v0, a1); }) == 0xFFFFFF80);
    CHECK(one(0, 0x8000, [](Asm& a) { a.seh(v0, a1); }) == 0xFFFF8000);
    CHECK(one(0, 0x80000006, [](Asm& a) { a.bitrev(v0, a1); }) == 0x60000001);
}

TEST(allegrex_multiply_divide) {
    const auto pair = [](std::uint32_t x, std::uint32_t y, auto&& body) {
        Rig rig;
        rig.cpu.gpr[a0] = x;
        rig.cpu.gpr[a1] = y;
        rig.cpu.hi = 0x11;
        rig.cpu.lo = 0x22;
        program(rig, body);
        return std::uint64_t{rig.cpu.hi} << 32 | rig.cpu.lo;
    };
    CHECK(pair(0xFFFFFFFF, 2, [](Asm& a) { a.mult(a0, a1); }) == 0xFFFFFFFFFFFFFFFEull);
    CHECK(pair(0xFFFFFFFF, 2, [](Asm& a) { a.multu(a0, a1); }) == 0x1FFFFFFFEull);
    CHECK(pair(3, 4, [](Asm& a) { a.madd(a0, a1); }) == 0x110000002Eull);
    CHECK(pair(0xFFFFFFFF, 2, [](Asm& a) { a.maddu(a0, a1); }) == 0x1300000020ull);
    CHECK(pair(3, 4, [](Asm& a) { a.msub(a0, a1); }) == 0x1100000016ull);
    CHECK(pair(0xFFFFFFFF, 2, [](Asm& a) { a.msub(a0, a1); }) == 0x1100000024ull);
    CHECK(pair(0xFFFFFFFF, 2, [](Asm& a) { a.msubu(a0, a1); }) == 0x0F00000024ull);
    CHECK(pair(100, 7, [](Asm& a) { a.div(a0, a1); }) == (2ull << 32 | 14));
    CHECK(pair(static_cast<std::uint32_t>(-100), 7, [](Asm& a) { a.div(a0, a1); }) ==
          (std::uint64_t{0xFFFFFFFE} << 32 | 0xFFFFFFF2));
    CHECK(pair(100, 7, [](Asm& a) { a.divu(a0, a1); }) == (2ull << 32 | 14));
    // What has no result: our own choice (from general knowledge of the PSP).
    CHECK(pair(5, 0, [](Asm& a) { a.div(a0, a1); }) == (5ull << 32 | 0xFFFFFFFF));
    CHECK(pair(0xFFFFFFFB, 0, [](Asm& a) { a.div(a0, a1); }) == (std::uint64_t{0xFFFFFFFB} << 32 | 1));
    CHECK(pair(5, 0, [](Asm& a) { a.divu(a0, a1); }) == (5ull << 32 | 0xFFFF));
    CHECK(pair(0x10000, 0, [](Asm& a) { a.divu(a0, a1); }) == (0x10000ull << 32 | 0xFFFFFFFF));
    CHECK(pair(0x80000000, 0xFFFFFFFF, [](Asm& a) { a.div(a0, a1); }) == (0xFFFFFFFFull << 32 | 0x80000000));
    CHECK(one(0x123, 0x456, [](Asm& a) {
              a.mthi(a0);
              a.mtlo(a1);
              a.mfhi(v0);
              a.mflo(v1);
              a.addu(v0, v0, v1);
          }) == 0x579);
}

TEST(allegrex_branches) {
    // Every branch, taken and not: bit n of v0 is set when branch n is taken, and the
    // delay slot (counted in v1) runs either way; a "likely" one only when taken.
    Rig rig;
    rig.cpu.gpr[a0] = 0xFFFFFFFF;  // -1
    rig.cpu.gpr[a1] = 1;
    int n = 0;
    program(rig, [&](Asm& a) {
        const auto t = [&](auto&& branch) {
            const std::string yes = "yes" + std::to_string(n);
            const std::string end = "end" + std::to_string(n);
            branch(yes);
            a.addiu(v1, v1, 1);
            a.b(end);
            a.nop();
            a.label(yes);
            a.ori(v0, v0, 1 << n);
            a.label(end);
            n++;
        };
        t([&](const std::string& l) { a.beq(a1, a1, l); });   // 0 taken
        t([&](const std::string& l) { a.beq(a0, a1, l); });   // 1
        t([&](const std::string& l) { a.bne(a0, a1, l); });   // 2 taken
        t([&](const std::string& l) { a.blez(a0, l); });      // 3 taken
        t([&](const std::string& l) { a.blez(a1, l); });      // 4
        t([&](const std::string& l) { a.bgtz(a1, l); });      // 5 taken
        t([&](const std::string& l) { a.bgtz(zero, l); });    // 6
        t([&](const std::string& l) { a.bltz(a0, l); });      // 7 taken
        t([&](const std::string& l) { a.bgez(zero, l); });    // 8 taken
        t([&](const std::string& l) { a.bgez(a0, l); });      // 9
        t([&](const std::string& l) { a.beql(a1, a1, l); });  // 10 taken
        t([&](const std::string& l) { a.beql(a0, a1, l); });  // 11 not: slot skipped
        t([&](const std::string& l) { a.bnel(a1, a1, l); });  // 12 not: skipped
        t([&](const std::string& l) { a.blezl(zero, l); });   // 13 taken
        t([&](const std::string& l) { a.bgtzl(a0, l); });     // 14 not: skipped
        t([&](const std::string& l) { a.bltzl(a1, l); });     // 15 not: skipped
    });
    CHECK(rig.cpu.gpr[v0] == (1u << 0 | 1u << 2 | 1u << 3 | 1u << 5 | 1u << 7 | 1u << 8 | 1u << 10 | 1u << 13));
    CHECK(rig.cpu.gpr[v1] == 12);  // 16 branches, four of them "likely" and not taken

    Rig links;
    program(links, [](Asm& a) {
        a.li(a0, 0xFFFFFFFF);
        a.bltzal(zero, "nowhere");  // not taken, links all the same
        a.nop();
        a.move(s0, ra);
        a.bgezal(zero, "one");
        a.nop();
        a.label("back");
        a.jal("two");
        a.addiu(v0, v0, 1);  // the delay slot, before the target
        a.label("after");
        a.la(t0, "three");
        a.ori(t0, t0, 3);  // counts for nothing
        a.jalr(s2, t0);
        a.nop();
        a.label("done");
        a.halt();
        a.label("one");
        a.move(s1, ra);
        a.j("back");
        a.nop();
        a.label("two");
        a.move(s3, ra);
        a.jr(ra);
        a.addiu(v0, v0, 10);
        a.label("three");
        a.bltzall(a0, "four");
        a.nop();
        a.label("nowhere");
        a.halt();
        a.label("four");
        a.move(s4, ra);
        a.bgezall(a0, "nowhere");  // not taken: the slot is skipped, the link is written
        a.addiu(v0, v0, 100);
        a.move(s5, ra);
        a.addiu(s2, s2, 2);
        a.jr(s2);
        a.nop();
    });
    CHECK(links.cpu.gpr[s0] == kMain + 16);  // lui, ori, bltzal, nop: ra = bltzal + 8
    CHECK(links.cpu.gpr[s1] == kMain + 28);
    CHECK(links.cpu.gpr[s3] == kMain + 36);
    CHECK(links.cpu.gpr[s2] == kMain + 56 + 2);
    CHECK(links.cpu.gpr[s5] == links.cpu.gpr[s4] + 16);
    CHECK(links.cpu.gpr[v0] == 11);
}

TEST(allegrex_load_store) {
    Rig rig;
    rig.poke(kData, 0x83828180);
    rig.poke(kData + 4, 0x87868584);
    rig.cpu.gpr[a0] = kData;
    program(rig, [](Asm& a) {
        a.lb(t0, 3, a0);
        a.lbu(t1, 3, a0);
        a.lh(t2, 2, a0);
        a.lhu(t3, 2, a0);
        a.lw(t4, 4, a0);
        a.sw(t4, 8, a0);
        a.sh(t4, 12, a0);
        a.sb(t4, 14, a0);
        a.lw(s0, -4, a0);
    });
    CHECK(rig.cpu.gpr[t0] == 0xFFFFFF83);
    CHECK(rig.cpu.gpr[t1] == 0x83);
    CHECK(rig.cpu.gpr[t2] == 0xFFFF8382);
    CHECK(rig.cpu.gpr[t3] == 0x8382);
    CHECK(rig.cpu.gpr[t4] == 0x87868584);
    CHECK(rig.mem32(kData + 8) == 0x87868584);
    CHECK(rig.mem32(kData + 12) == 0x00848584);

    // lwl, lwr, swl, swr at all four offsets.
    const std::uint32_t lwl[4] = {0x80223344, 0x81803344, 0x82818044, 0x83828180};
    const std::uint32_t lwr[4] = {0x83828180, 0x11838281, 0x11228382, 0x11223383};
    const std::uint32_t swl[4] = {0x83828111, 0x83821122, 0x83112233, 0x11223344};
    const std::uint32_t swr[4] = {0x11223344, 0x22334480, 0x33448180, 0x44828180};
    for (int off = 0; off < 4; off++) {
        Rig r;
        r.poke(kData, 0x83828180);
        r.poke(kData + 8, 0x83828180);
        r.poke(kData + 12, 0x83828180);
        r.cpu.gpr[a0] = kData + off;
        r.cpu.gpr[t0] = r.cpu.gpr[t1] = r.cpu.gpr[t2] = 0x11223344;
        program(r, [](Asm& a) {
            a.lwl(t0, 0, a0);
            a.lwr(t1, 0, a0);
            a.swl(t2, 8, a0);
            a.swr(t2, 12, a0);
        });
        CHECK(r.cpu.gpr[t0] == lwl[off]);
        CHECK(r.cpu.gpr[t1] == lwr[off]);
        CHECK(r.mem32(kData + 8) == swl[off]);
        CHECK(r.mem32(kData + 12) == swr[off]);
    }

    // The same memory through the segments, and the scratchpad.
    Rig seg;
    program(seg, [](Asm& a) {
        a.li(t0, 0xCAFE);
        a.li(t1, kData);
        a.sw(t0, 0, t1);
        a.li(t2, kData - 0x80000000);  // the same physical word, user segment
        a.lw(s0, 0, t2);
        a.li(t2, kData - 0x80000000 + 0x40000000);  // uncached
        a.lw(s1, 0, t2);
        a.li(t2, kData + 0x20000000);
        a.lw(s2, 0, t2);
        a.li(t2, 0x00010000);
        a.sw(t0, 4, t2);
        a.lw(s3, 4, t2);
    });
    CHECK(seg.cpu.gpr[s0] == 0xCAFE && seg.cpu.gpr[s1] == 0xCAFE && seg.cpu.gpr[s2] == 0xCAFE);
    CHECK(seg.cpu.gpr[s3] == 0xCAFE);

    // ll and sc.
    Rig linked;
    linked.cpu.gpr[a0] = kData;
    program(linked, [](Asm& a) {
        a.li(t0, 5);
        a.sc(t0, 0, a0);  // without ll: fails, stores nothing
        a.move(s0, t0);
        a.ll(t1, 0, a0);
        a.li(t0, 6);
        a.sc(t0, 0, a0);
        a.move(s1, t0);
    });
    CHECK(linked.cpu.gpr[s0] == 0 && linked.cpu.gpr[s1] == 1 && linked.mem32(kData) == 6);
}

TEST(allegrex_unknown_stops) {
    const auto stopped = [](auto&& body, const char* kind) {
        Rig rig;
        Asm a(kMain);
        body(a);
        a.halt();
        rig.load(a);
        const RunResult result = rig.cpu.run(1000);
        CHECK(result.reason == StopReason::Fault);
        CHECK(rig.diag.stopped());
        CHECK(rig.diag.report().kind == kind);
        CHECK(rig.cpu.pc() == rig.diag.report().pc);
        return rig.cpu.pc();
    };
    CHECK(stopped(
              [](Asm& a) {
                  a.nop();
                  a.word(0x00000001);
              },
              "unknown instruction") == kMain + 4);
    CHECK(stopped(
              [](Asm& a) {
                  a.li(t0, 0x89000000);
                  a.lw(t1, 0, t0);
              },
              "unmapped access") == kMain + 8);
    CHECK(stopped(
              [](Asm& a) {
                  a.li(t0, 0x89000000);
                  a.sw(t1, 0, t0);
              },
              "unmapped access") == kMain + 8);
    CHECK(stopped(
              [](Asm& a) {
                  a.li(t0, 0x89000000);
                  a.jr(t0);
                  a.nop();
              },
              "unmapped access") == 0x89000000);
    CHECK(stopped(
              [](Asm& a) {
                  a.li(t0, kDevice + 0x80);
                  a.lw(t1, 0, t0);
              },
              "unmapped access") == kMain + 8);
    stopped([](Asm& a) { a.word(0x7000003E); }, "unknown instruction");  // dret: the debug unit is not modelled
    stopped([](Asm& a) { a.mfc0(t0, 7); }, "unknown register");
    stopped([](Asm& a) { a.mtc0(t0, 7); }, "unknown register");
    stopped([](Asm& a) { a.word(Asm::r(0x1F, t0, t1, 0, 8, 0x04)); }, "unknown instruction");  // ins, msb < lsb
}

// ---------------------------------------------------------------- FPU

constexpr std::uint32_t bits(float f) { return std::bit_cast<std::uint32_t>(f); }

// fd = f0 after an instruction on fs = f1 and ft = f2.
template <typename F>
std::uint32_t fpu(std::uint32_t x, std::uint32_t y, const F& instruction, std::uint32_t control = 0) {
    Rig rig;
    rig.cpu.fpr[1] = x;
    rig.cpu.fpr[2] = y;
    rig.cpu.fcr31 = control;
    program(rig, instruction);
    return rig.cpu.fpr[0];
}

TEST(allegrex_fpu_arithmetic) {
    CHECK(fpu(bits(1.5f), bits(2.25f), [](Asm& a) { a.add_s(0, 1, 2); }) == bits(3.75f));
    CHECK(fpu(bits(1.5f), bits(2.25f), [](Asm& a) { a.sub_s(0, 1, 2); }) == bits(-0.75f));
    CHECK(fpu(bits(1.5f), bits(2.25f), [](Asm& a) { a.mul_s(0, 1, 2); }) == bits(3.375f));
    CHECK(fpu(bits(3.0f), bits(2.0f), [](Asm& a) { a.div_s(0, 1, 2); }) == bits(1.5f));
    CHECK(fpu(bits(9.0f), 0, [](Asm& a) { a.sqrt_s(0, 1); }) == bits(3.0f));
    CHECK(fpu(bits(-9.0f), 0, [](Asm& a) { a.abs_s(0, 1); }) == bits(9.0f));
    CHECK(fpu(0x7F800001, 0, [](Asm& a) { a.mov_s(0, 1); }) == 0x7F800001);
    CHECK(fpu(bits(9.0f), 0, [](Asm& a) { a.neg_s(0, 1); }) == bits(-9.0f));
    CHECK(fpu(bits(1.0f), 0, [](Asm& a) { a.div_s(0, 1, 2); }) == 0x7F800000);
    CHECK(fpu(0, 0, [](Asm& a) { a.div_s(0, 1, 2); }) == 0x7FC00000);  // our default NaN
    Rig rig;
    rig.poke(kData, bits(2.5f));
    rig.cpu.gpr[a0] = kData;
    program(rig, [](Asm& a) {
        a.lwc1(4, 0, a0);
        a.mfc1(t0, 4);
        a.mtc1(t0, 5);
        a.swc1(5, 4, a0);
        a.cfc1(t1, 0);
    });
    CHECK(rig.cpu.gpr[t0] == bits(2.5f) && rig.mem32(kData + 4) == bits(2.5f));
    CHECK(rig.cpu.gpr[t1] == 0x3351);
}

TEST(allegrex_fpu_rounding) {
    // 1 + 2^-25 lies between 1 and the next float above it.
    const std::uint32_t one = bits(1.0f);
    const std::uint32_t tiny = bits(0x1p-25f);
    const std::uint32_t up = one + 1;
    const auto add = [](Asm& a) { a.add_s(0, 1, 2); };
    CHECK(fpu(one, tiny, add, 0) == one);  // nearest
    CHECK(fpu(one, tiny, add, 1) == one);  // towards zero
    CHECK(fpu(one, tiny, add, 2) == up);   // up
    CHECK(fpu(one, tiny, add, 3) == one);  // down
    CHECK(fpu(bits(-1.0f), bits(-0x1p-25f), add, 3) == bits(-1.0f) + 1);
    CHECK(fpu(0x01000001, 0, [](Asm& a) { a.cvt_s_w(0, 1); }, 2) == 0x4B800001);
    CHECK(fpu(0x01000001, 0, [](Asm& a) { a.cvt_s_w(0, 1); }, 0) == 0x4B800000);
    // With FS, what would be denormal is zero.
    CHECK(fpu(bits(0x1p-126f), bits(0.5f), [](Asm& a) { a.mul_s(0, 1, 2); }, 0) != 0);
    CHECK(fpu(bits(0x1p-126f), bits(0.5f), [](Asm& a) { a.mul_s(0, 1, 2); }, 1u << 24) == 0);
}

TEST(allegrex_fpu_convert) {
    const auto to_word = [](float x, void (Asm::*op)(int, int), std::uint32_t control = 0) {
        return static_cast<std::int32_t>(fpu(bits(x), 0, [op](Asm& a) { (a.*op)(0, 1); }, control));
    };
    CHECK(to_word(2.5f, &Asm::round_w_s) == 2);
    CHECK(to_word(3.5f, &Asm::round_w_s) == 4);
    CHECK(to_word(-2.7f, &Asm::trunc_w_s) == -2);
    CHECK(to_word(2.2f, &Asm::ceil_w_s) == 3);
    CHECK(to_word(-2.2f, &Asm::floor_w_s) == -3);
    CHECK(to_word(2.5f, &Asm::cvt_w_s, 0) == 2);
    CHECK(to_word(2.5f, &Asm::cvt_w_s, 2) == 3);
    CHECK(to_word(-2.5f, &Asm::cvt_w_s, 1) == -2);
    CHECK(to_word(-2.5f, &Asm::cvt_w_s, 3) == -3);
    // Out of range and not a number.
    CHECK(to_word(3e9f, &Asm::cvt_w_s) == 0x7FFFFFFF);
    CHECK(to_word(-3e9f, &Asm::cvt_w_s) == -0x7FFFFFFF - 1);
    CHECK(to_word(std::bit_cast<float>(0x7FC00000u), &Asm::trunc_w_s) == 0x7FFFFFFF);
    CHECK(to_word(std::bit_cast<float>(0xFF800000u), &Asm::round_w_s) == -0x7FFFFFFF - 1);
    CHECK(to_word(-2147483648.0f, &Asm::trunc_w_s) == -0x7FFFFFFF - 1);
    CHECK(fpu(static_cast<std::uint32_t>(-7), 0, [](Asm& a) { a.cvt_s_w(0, 1); }) == bits(-7.0f));
}

TEST(allegrex_fpu_compare) {
    // The condition for each of the 16 compares on less, equal, greater and unordered.
    const std::uint32_t nan = 0x7FC00000;
    const std::uint32_t pairs[4][2] = {
        {bits(1.0f), bits(2.0f)}, {bits(2.0f), bits(2.0f)}, {bits(3.0f), bits(2.0f)}, {nan, bits(2.0f)}};
    for (int cond = 0; cond < 16; cond++) {
        for (int k = 0; k < 4; k++) {
            Rig rig;
            rig.cpu.fpr[1] = pairs[k][0];
            rig.cpu.fpr[2] = pairs[k][1];
            rig.cpu.fcr31 = k == 0 ? 0 : 1u << 23;  // a stale condition must not survive
            program(rig, [cond](Asm& a) {
                a.c_s(cond, 1, 2);
                a.nop();
                a.bc1t("yes");
                a.nop();
                a.li(v0, 2);
                a.halt();
                a.label("yes");
                a.li(v0, 1);
            });
            const bool expected = (k == 0 && (cond & 4)) || (k == 1 && (cond & 2)) || (k == 3 && (cond & 1));
            CHECK(rig.cpu.gpr[v0] == (expected ? 1u : 2u));
        }
    }
    Rig rig;
    program(rig, [](Asm& a) {
        a.li(t0, 1u << 23);
        a.ctc1(t0, 31);
        a.bc1fl("no");
        a.addiu(v0, v0, 100);  // skipped
        a.bc1tl("yes");
        a.addiu(v0, v0, 1);
        a.halt();
        a.label("yes");
        a.ctc1(zero, 31);
        a.bc1f("no");
        a.addiu(v0, v0, 2);
        a.label("no");
    });
    CHECK(rig.cpu.gpr[v0] == 3);
}

TEST(allegrex_fpu_exceptions) {
    // An enabled cause traps; the destination keeps its value.
    const auto trapped = [](std::uint32_t x, std::uint32_t y, std::uint32_t control, auto&& op) {
        Rig rig;
        rig.cpu.fpr[1] = x;
        rig.cpu.fpr[2] = y;
        rig.cpu.fpr[0] = 123;
        rig.cpu.fcr31 = control;
        Asm h(kVector);
        h.li(s0, 1);
        h.halt();
        rig.load(h, kVector);
        program(rig, op);
        return rig.cpu.gpr[s0] == 1 && rig.cpu.fpr[0] == 123 && (rig.cpu.cop0[c0::cause] >> 2 & 31) == excode::fpu;
    };
    const auto divide = [](Asm& a) { a.div_s(0, 1, 2); };
    const auto multiply = [](Asm& a) { a.mul_s(0, 1, 2); };
    CHECK(trapped(bits(1.0f), 0, 0x0E00, divide));               // division by zero
    CHECK(trapped(0, 0, 0x0E00, divide));                        // invalid
    CHECK(trapped(bits(3e38f), bits(10.0f), 0x0E00, multiply));  // overflow
    CHECK(!trapped(bits(1.0f), 0, 0x0800, divide));              // not enabled
    Rig rig;
    rig.cpu.fpr[1] = bits(1.0f);
    program(rig, [&](Asm& a) {
        a.div_s(0, 1, 2);
        a.cfc1(t0, 31);
        a.add_s(3, 1, 1);
        a.cfc1(t1, 31);
    });
    CHECK(rig.cpu.gpr[t0] == ((1u << 15) | (1u << 5)));  // cause Z and flag Z
    CHECK(rig.cpu.gpr[t1] == (1u << 5));                 // the flag stays, the cause does not
    // Traps for inexact and underflow are not modelled: enabling one stops.
    Rig other;
    Asm a(kMain);
    a.li(t0, 1u << 7);
    a.ctc1(t0, 31);
    a.halt();
    other.load(a);
    CHECK(other.cpu.run(100).reason == StopReason::Fault);
}

// ---------------------------------------------------------------- coprocessor 0

// A handler that notes cause, EPC and BadVAddr in s0, s1, s2 and halts.
void noting_handler(Rig& rig) {
    Asm h(kVector);
    h.mfc0(s0, c0::cause);
    h.mfc0(s1, c0::epc);
    h.mfc0(s2, c0::badvaddr);
    h.mfc0(s3, c0::status);
    h.mtc0(zero, c0::status);  // nothing ends this halt
    h.halt();
    rig.load(h, kVector);
}

TEST(allegrex_cop0) {
    Rig rig;
    program(rig, [](Asm& a) {
        a.li(t0, 0x12345678);
        a.ctc0(t0, 4);
        a.ctc0(t0, 31);
        a.cfc0(s0, 4);
        a.cfc0(s1, 31);
        a.cfc0(s2, 5);
        a.mtc0(t0, c0::epc);
        a.mfc0(s3, c0::epc);
        a.mfc0(s4, c0::cpuid);
        a.li(t1, 0x88001000);
        a.mtc0(t1, c0::ebase);
        a.mfc0(s5, c0::ebase);
        a.mtc0(t0, c0::cause);  // only the two software bits take
        a.mfc0(s6, c0::cause);
        a.li(t0, 1);
        a.mtic(zero);
        a.mfic(s7);
        a.mtic(t0);
        a.mfic(t7);
    });
    CHECK(rig.cpu.gpr[s0] == 0x12345678 && rig.cpu.gpr[s1] == 0x12345678 && rig.cpu.gpr[s2] == 0);
    CHECK(rig.cpu.gpr[s3] == 0x12345678 && rig.cpu.gpr[s4] == 0 && rig.cpu.gpr[s5] == 0x88001000);
    CHECK(rig.cpu.gpr[s6] == (0x12345678 & 0x300));
    CHECK(rig.cpu.gpr[s7] == 0 && rig.cpu.gpr[t7] == 1);
}

TEST(allegrex_exceptions) {
    struct Case {
        unsigned code;
        void (*body)(Asm&);
        std::uint32_t badvaddr;
    };
    const Case cases[] = {
        {excode::syscall, [](Asm& a) { a.syscall(0x123); }, 0},
        {excode::breakpoint, [](Asm& a) { a.brk(7); }, 0},
        {excode::overflow,
         [](Asm& a) {
             a.lui(t0, 0x7FFF);
             a.add(t1, t0, t0);
         },
         0},
        {excode::overflow,
         [](Asm& a) {
             a.lui(t0, 0x8000);
             a.addiu(t2, zero, 1);
             a.sub(t1, t0, t2);
         },
         0},
        {excode::overflow,
         [](Asm& a) {
             a.lui(t0, 0x8000);
             a.addi(t1, t0, -1);
         },
         0},
        {excode::trap, [](Asm& a) { a.teq(zero, zero); }, 0},
        {excode::address_load,
         [](Asm& a) {
             a.li(t0, kData + 1);
             a.lw(t1, 0, t0);
         },
         kData + 1},
        {excode::address_load,
         [](Asm& a) {
             a.li(t0, kData + 1);
             a.lh(t1, 0, t0);
         },
         kData + 1},
        {excode::address_store,
         [](Asm& a) {
             a.li(t0, kData + 2);
             a.sw(t1, 0, t0);
         },
         kData + 2},
    };
    for (const Case& c : cases) {
        Rig rig;
        noting_handler(rig);
        rig.cpu.gpr[t1] = 0x55;
        program(rig, c.body);
        CHECK((rig.cpu.gpr[s0] >> 2 & 31) == c.code);
        CHECK(rig.cpu.gpr[s3] & c0status::exl);
        if (c.badvaddr)
            CHECK(rig.cpu.gpr[s2] == c.badvaddr);
        if (c.code == excode::overflow)
            CHECK(rig.cpu.gpr[t1] == 0x55);  // nothing is written
    }
    // The syscall's number is at hand in register 21.
    Rig rig;
    noting_handler(rig);
    program(rig, [](Asm& a) { a.syscall(0x123); });
    CHECK(rig.cpu.cop0[c0::syscall] == 0x123 << 2);
    CHECK(rig.cpu.gpr[s1] == kMain);
    // No trap taken when the condition is false.
    Rig no;
    noting_handler(no);
    program(no, [](Asm& a) {
        a.tne(zero, zero);
        a.li(v0, 1);
    });
    CHECK(no.cpu.gpr[v0] == 1 && no.cpu.gpr[s0] == 0);
}

TEST(allegrex_exception_delay_slot) {
    Rig rig;
    noting_handler(rig);
    program(rig, [](Asm& a) {
        a.nop();
        a.beq(zero, zero, "on");
        a.syscall(0);
        a.label("on");
    });
    CHECK(rig.cpu.gpr[s1] == kMain + 4);  // the branch
    CHECK(rig.cpu.gpr[s0] & c0cause::bd);
    // Also in the slot of a branch not taken.
    Rig not_taken;
    noting_handler(not_taken);
    program(not_taken, [](Asm& a) {
        a.bne(zero, zero, "on");
        a.syscall(0);
        a.label("on");
    });
    CHECK(not_taken.cpu.gpr[s1] == kMain && (not_taken.cpu.gpr[s0] & c0cause::bd));
    // A second exception under EXL keeps EPC; eret returns and lets go.
    Rig nested;
    Asm h(kVector);
    h.addiu(s0, s0, 1);
    h.slti(t0, s0, 2);
    h.beq(t0, zero, "back");
    h.nop();
    h.syscall(0);  // inside the handler
    h.label("back");
    h.mfc0(s1, c0::epc);
    h.addiu(t1, s1, 4);
    h.mtc0(t1, c0::epc);
    h.eret();
    h.li(s2, 1);  // eret has no delay slot
    nested.load(h, kVector);
    program(nested, [](Asm& a) {
        a.syscall(0);
        a.li(v0, 7);
    });
    CHECK(nested.cpu.gpr[s0] == 2 && nested.cpu.gpr[s1] == kMain && nested.cpu.gpr[s2] == 0);
    CHECK(nested.cpu.gpr[v0] == 7);
    CHECK(!(nested.cpu.cop0[c0::status] & c0status::exl));
}

TEST(allegrex_privileges) {
    // Without CU1 an FPU instruction is refused, with the unit's number.
    Rig rig;
    noting_handler(rig);
    rig.cpu.cop0[c0::status] = 0;
    program(rig, [](Asm& a) { a.add_s(0, 0, 0); });
    CHECK((rig.cpu.gpr[s0] >> 2 & 31) == excode::unusable && (rig.cpu.gpr[s0] >> 28 & 3) == 1);
    // User mode: eret goes there; kernel addresses and COP0 are closed.
    const auto in_user = [](void (*body)(Asm&), unsigned code) {
        Rig r;
        noting_handler(r);
        Asm u(0x08001000);
        body(u);
        u.halt();
        r.load(u, 0x08001000);
        program(r, [](Asm& a) {
            a.li(t0, 0x08001000);
            a.mtc0(t0, c0::epc);
            a.li(t0, c0status::user | c0status::exl);
            a.mtc0(t0, c0::status);
            a.eret();
        });
        CHECK((r.cpu.gpr[s0] >> 2 & 31) == code);
    };
    in_user(
        [](Asm& a) {
            a.lui(t0, 0x8808);
            a.lw(t1, 0, t0);
        },
        excode::address_load);
    in_user(
        [](Asm& a) {
            a.lui(t0, 0x8808);
            a.sw(t1, 0, t0);
        },
        excode::address_store);
    in_user([](Asm& a) { a.mfc0(t0, c0::status); }, excode::unusable);
    // Interrupts off and as they were are a program's too, and so are the caches' commands.
    in_user(
        [](Asm& a) {
            a.mfic(t0);
            a.mtic(zero);
            a.mtic(t0);
            a.cache(0x18, 0, zero);
            a.cache(0x04, 0, zero);
            a.syscall(0);
        },
        excode::syscall);
    in_user(
        [](Asm& a) {
            a.lui(t0, 0x8800);
            a.jr(t0);
            a.nop();
        },
        excode::address_load);
    in_user(
        [](Asm& a) {
            a.lui(t0, 0x4808);
            a.lw(t1, 0, t0);
            a.syscall(0);
        },
        excode::syscall);
}

TEST(allegrex_interrupts) {
    // A line ends a halt; with interrupts on it is taken, the handler lowers it, eret goes on.
    Rig rig;
    Asm h(kVector);
    h.mfc0(s0, c0::cause);
    h.mfc0(s1, c0::epc);
    h.li(t0, kDevice);
    h.li(t1, 2);  // lower line 0
    h.sw(t1, 0, t0);
    h.eret();
    rig.load(h, kVector);
    Asm a(kMain);
    a.li(t0, c0status::ie | (1u << 10));
    a.mtc0(t0, c0::status);
    a.halt();
    a.li(v0, 9);
    a.halt();
    rig.load(a);
    CHECK(rig.cpu.run(1000).reason == StopReason::Sleep);
    CHECK(rig.cpu.sleeping());
    const RunResult idle = rig.cpu.run(1000);
    CHECK(idle.reason == StopReason::Sleep && idle.cycles == 0);
    rig.cpu.set_irq(1, true);  // not in the mask: stays asleep
    CHECK(rig.cpu.run(1000).cycles == 0);
    rig.cpu.set_irq(1, false);
    rig.cpu.set_irq(0, true);
    CHECK(rig.cpu.run(1000).reason == StopReason::Sleep);  // the second halt
    CHECK(rig.cpu.gpr[v0] == 9);
    CHECK(rig.cpu.gpr[s0] == (1u << 10));
    CHECK(rig.cpu.gpr[s1] == kMain + 16);  // after the halt
    CHECK(!rig.diag.stopped());

    // mtic holds it off; mtic lets it in.
    Rig held;
    noting_handler(held);
    held.cpu.set_irq(0, true);
    program(held, [](Asm& p) {
        p.mtic(zero);
        p.li(t0, 1u << 10);
        p.mtc0(t0, c0::status);
        p.li(v0, 1);
        p.li(v0, 2);
        p.li(t1, 1);
        p.mtic(t1);
        p.li(v1, 3);
    });
    CHECK(held.cpu.gpr[v0] == 2 && held.cpu.gpr[v1] == 0);
    CHECK(held.cpu.gpr[s1] == kMain + 44);

    // It is the bit of Status: a Status put back turns interrupts on after mtic turned them off.
    Rig back;
    noting_handler(back);
    back.cpu.set_irq(0, true);
    program(back, [](Asm& p) {
        p.li(t0, c0status::ie);
        p.mtc0(t0, c0::status);
        p.mtic(zero);
        p.mfc0(t2, c0::status);
        p.li(t0, c0status::ie | (1u << 10));
        p.mtc0(t0, c0::status);
        p.li(v0, 1);
    });
    CHECK(back.cpu.gpr[t2] == 0 && back.cpu.gpr[v0] == 0);

    // Not between a branch and its delay slot: the pair is finished first.
    Rig slot;
    noting_handler(slot);
    Asm p(kMain);
    p.li(t0, c0status::ie | (1u << 10));
    p.mtc0(t0, c0::status);
    p.beq(zero, zero, "on");
    p.addiu(v0, zero, 1);
    p.label("on");
    p.nop();
    p.halt();
    slot.load(p);
    CHECK(slot.cpu.run(4).cycles == 4);  // up to the branch
    slot.cpu.set_irq(0, true);
    slot.run_to_halt();
    CHECK(slot.cpu.gpr[v0] == 1);
    CHECK(slot.cpu.gpr[s1] == kMain + 20 && !(slot.cpu.gpr[s0] & c0cause::bd));

    // The software bits of Cause raise interrupts too.
    Rig soft;
    noting_handler(soft);
    program(soft, [](Asm& q) {
        q.li(t0, c0status::ie | 0x100);
        q.mtc0(t0, c0::status);
        q.li(t0, 0x100);
        q.mtc0(t0, c0::cause);
        q.li(v0, 1);
    });
    CHECK(soft.cpu.gpr[s0] == 0x100 && soft.cpu.gpr[v0] == 0);

    // A device ends the run; the next one goes on.
    Rig ended;
    Asm e(kMain);
    e.li(t0, kDevice);
    e.li(t1, 1);
    e.sw(t1, 0, t0);
    e.li(v0, 5);
    e.halt();
    ended.load(e);
    const RunResult first = ended.cpu.run(1000);
    CHECK(first.reason == StopReason::Requested && first.cycles == 5 && ended.cpu.gpr[v0] == 0);
    ended.run_to_halt();
    CHECK(ended.cpu.gpr[v0] == 5);
}

TEST(allegrex_timer) {
    Rig rig;
    noting_handler(rig);
    Asm a(kMain);
    a.li(t0, 100);
    a.mtc0(t0, c0::compare);
    a.li(t0, c0status::ie | c0cause::timer);
    a.mtc0(t0, c0::status);
    a.mtc0(zero, c0::count);
    a.label("spin");
    a.b("spin");
    a.addiu(v0, v0, 1);
    rig.load(a);
    rig.run_to_halt();
    CHECK(rig.cpu.gpr[s0] & c0cause::timer);
    CHECK(rig.cpu.gpr[v0] >= 49 && rig.cpu.gpr[v0] <= 51);  // 100 cycles, two a turn
    // Writing Compare takes the request back.
    rig.cpu.write_cop0(c0::compare, 1000);
    CHECK(!(rig.cpu.cop0[c0::cause] & c0cause::timer));

    // The timer ends a halt; the time slept counts.
    Rig sleeper;
    noting_handler(sleeper);
    Asm s(kMain);
    s.mtc0(zero, c0::count);
    s.li(t0, 5000);
    s.mtc0(t0, c0::compare);
    s.li(t0, c0cause::timer);  // in the mask, interrupts off: the halt ends, nothing is taken
    s.mtc0(t0, c0::status);
    s.halt();
    s.mfc0(v0, c0::count);
    s.mtc0(zero, c0::status);
    s.halt();
    sleeper.load(s);
    const RunResult part = sleeper.cpu.run(1000);
    CHECK(part.reason == StopReason::Sleep && part.cycles == 1000);
    const RunResult rest = sleeper.cpu.run(100000);
    CHECK(rest.reason == StopReason::Sleep);
    CHECK(sleeper.cpu.gpr[v0] >= 5000 && sleeper.cpu.gpr[v0] <= 5002);
    CHECK(sleeper.cpu.gpr[s0] == 0);

    // Time that passes without the core being run.
    Rig away;
    away.cpu.write_cop0(c0::compare, 50);
    away.cpu.write_cop0(c0::count, 0);
    away.cpu.pass(49);
    CHECK(away.cpu.read_cop0(c0::count) == 49 && !(away.cpu.cop0[c0::cause] & c0cause::timer));
    away.cpu.pass(1);
    CHECK(away.cpu.cop0[c0::cause] & c0cause::timer);
}

TEST(allegrex_reset_nmi) {
    Rig rig;
    rig.cpu.reset();
    CHECK(rig.cpu.pc() == 0xBFC00000);
    CHECK(rig.cpu.cop0[c0::status] & c0status::erl);
    rig.cpu.set_pc(kMain);
    rig.cpu.cop0[c0::status] = 0;
    Asm a(kMain);
    a.nop();
    a.nop();
    a.halt();
    rig.load(a);
    CHECK(rig.cpu.run(1).cycles == 1);
    rig.cpu.nmi();
    CHECK(rig.cpu.pc() == 0xBFC00000);
    CHECK(rig.cpu.cop0[c0::errorepc] == kMain + 4);
    CHECK(rig.cpu.cop0[c0::status] & c0status::erl);
    // eret under ERL returns through ErrorEPC.
    auto sram = std::make_shared<Ram>(0x1000);
    rig.bus.map_ram(0x1FC00000, sram, 0, 0x1000, "sram");
    Asm n(0xBFC00000);
    n.eret();
    CHECK(rig.bus.write_block(0x1FC00000, n.bytes()));
    rig.run_to_halt();
    CHECK(!(rig.cpu.cop0[c0::status] & c0status::erl));
    CHECK(rig.cpu.pc() == kMain + 12);
}

// ---------------------------------------------------------------- kept code

// Runs a function, changes its first instruction, runs it again. v0 and v1 are what it
// returned each time.
void rewriting(Rig& rig, void (*maintain)(Asm&)) {
    program(rig, [maintain](Asm& a) {
        a.la(s0, "function");
        a.jalr(ra, s0);
        a.nop();
        a.move(s1, v0);
        a.li(t0, 0x24020002);  // addiu v0, zero, 2
        a.sw(t0, 0, s0);
        maintain(a);
        a.jalr(ra, s0);
        a.nop();
        a.move(v1, v0);
        a.move(v0, s1);
        a.halt();
        a.org(kMain + 0x200);
        a.label("function");
        a.addiu(v0, zero, 1);
        a.jr(ra);
        a.nop();
    });
}

TEST(allegrex_code_cache) {
    Rig stale;
    rewriting(stale, [](Asm&) {});
    CHECK(stale.cpu.gpr[v0] == 1 && stale.cpu.gpr[v1] == 1);  // as a real instruction cache would
    for (int kind : {0x08, 0x04, 0x00}) {                     // a line by address; by index
        Rig rig;
        static int op;
        op = kind;
        rewriting(rig, [](Asm& a) { a.cache(op, 0, s0); });
        CHECK(rig.cpu.gpr[v1] == 2);
    }
    Rig data;
    rewriting(data, [](Asm& a) { a.cache(0x1B, 0, s0); });  // the data cache: nothing for code
    CHECK(data.cpu.gpr[v1] == 1);
    Rig other_line;
    rewriting(other_line, [](Asm& a) { a.cache(0x08, 0x40, s0); });
    CHECK(other_line.cpu.gpr[v1] == 1);
    Rig decoded;
    decoded.cpu.keep_code(false);
    rewriting(decoded, [](Asm&) {});
    CHECK(decoded.cpu.gpr[v1] == 2);

    // A write from outside says so itself.
    Rig outside;
    Asm a(kMain);
    a.label("again");
    a.addiu(v0, zero, 1);
    a.halt();
    a.b("again");
    a.nop();
    outside.load(a);
    outside.run_to_halt();
    outside.poke(kMain, 0x24020002);
    outside.cpu.set_irq(0, true);
    outside.cpu.cop0[c0::status] = 1u << 10;
    CHECK(outside.cpu.run(4).cycles == 4);
    CHECK(outside.cpu.gpr[v0] == 1);
    outside.cpu.invalidate_code(kMain & 0x1FFFFFFF, 4);
    outside.cpu.set_pc(kMain);
    CHECK(outside.cpu.run(1).cycles == 1);
    CHECK(outside.cpu.gpr[v0] == 2);
}

// A program that does a bit of everything, run whole, in slices and without kept code.
TEST(allegrex_same_run) {
    const auto run = [](std::uint64_t slice, bool keep) {
        Rig rig;
        rig.cpu.keep_code(keep);
        Asm h(kVector);
        h.addiu(k0, k0, 1);
        h.mfc0(k1, c0::compare);
        h.addiu(k1, k1, 77);
        h.mtc0(k1, c0::compare);
        h.eret();
        rig.load(h, kVector);
        Asm a(kMain);
        a.li(t0, c0status::ie | c0cause::timer | c0status::cu1);
        a.mtc0(t0, c0::status);
        a.li(t1, 50);
        a.mtc0(t1, c0::compare);
        a.li(a0, kData);
        a.li(s0, 1000);
        a.label("loop");
        a.multu(s0, s0);
        a.mflo(t2);
        a.sw(t2, 0, a0);
        a.lwl(t3, 2, a0);
        a.addu(v0, v0, t3);
        a.mtc1(t2, 0);
        a.cvt_s_w(1, 0);
        a.add_s(2, 2, 1);
        a.jal("leaf");
        a.addiu(a0, a0, 4);
        a.addiu(s0, s0, -1);
        a.bne(s0, zero, "loop");
        a.nop();
        a.mtc0(zero, c0::status);
        a.halt();
        a.label("leaf");
        a.jr(ra);
        a.rotr(v0, v0, 3);
        rig.load(a);
        std::uint64_t cycles = 0;
        for (int turns = 0;; turns++) {
            CHECK(turns < 100000);
            const RunResult result = rig.cpu.run(slice);
            cycles += result.cycles;
            CHECK(!rig.diag.stopped());
            if (result.reason == StopReason::Sleep)
                break;
            CHECK(cycles < 100000);
        }
        std::vector<std::uint64_t> state(rig.cpu.gpr, rig.cpu.gpr + 32);
        state.push_back(rig.cpu.fpr[2]);
        state.push_back(cycles);
        state.push_back(rig.cpu.instructions());
        return state;
    };
    const auto whole = run(1000000, true);
    CHECK(whole[k0] > 100);  // the timer did interrupt
    CHECK(run(1, true) == whole);
    CHECK(run(7, true) == whole);
    CHECK(run(1000000, false) == whole);
}

}  // namespace

}  // namespace vitaemu
