// ARM core tests: hand-assembled instruction words run on ArmCore.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <format>
#include <functional>
#include <initializer_list>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "core/bus.h"
#include "core/diagnostics.h"
#include "cpu/arm/arm_core.h"
#include "cpu/arm/arm_cost.h"
#include "cpu/arm/arm_group.h"
#include "cpu/arm/arm_monitor.h"
#include "cpu/arm/arm_preload.h"
#include "cpu/arm/arm_step.h"
#include "test_util.h"

namespace vitaemu {

namespace {

// The few ARM-state encodings the programs below use (condition: always).
constexpr std::uint32_t movw(unsigned rd, std::uint32_t imm16) {
    return 0xE3000000u | ((imm16 >> 12) << 16) | (rd << 12) | (imm16 & 0xFFF);
}
constexpr std::uint32_t movt(unsigned rd, std::uint32_t imm16) {
    return 0xE3400000u | ((imm16 >> 12) << 16) | (rd << 12) | (imm16 & 0xFFF);
}
constexpr std::uint32_t add_imm(unsigned rd, unsigned rn, std::uint32_t imm8) {
    return 0xE2800000u | (rn << 16) | (rd << 12) | imm8;
}
constexpr std::uint32_t ldr(unsigned rt, unsigned rn, std::uint32_t imm12) {
    return 0xE5900000u | (rn << 16) | (rt << 12) | imm12;
}
constexpr std::uint32_t str(unsigned rt, unsigned rn, std::uint32_t imm12) {
    return 0xE5800000u | (rn << 16) | (rt << 12) | imm12;
}
constexpr std::uint32_t ldrb(unsigned rt, unsigned rn, std::uint32_t imm12) {
    return 0xE5D00000u | (rn << 16) | (rt << 12) | imm12;
}
constexpr std::uint32_t b(std::uint32_t at, std::uint32_t to) {
    return 0xEA000000u | (((to - at - 8) >> 2) & 0xFFFFFF);
}
constexpr std::uint32_t bx(unsigned rm) { return 0xE12FFF10u | rm; }
constexpr std::uint32_t kWfi = 0xE320F003u;
// Two 16-bit Thumb instructions as the word that holds them, first one at the lower address.
constexpr std::uint32_t thumb(std::uint32_t first, std::uint32_t second) { return first | (second << 16); }

// More ARM-state encodings (condition: always), for the system-mode tests.
constexpr std::uint32_t mov_imm(unsigned rd, std::uint32_t imm12) { return 0xE3A00000u | (rd << 12) | imm12; }
constexpr std::uint32_t orr_imm(unsigned rd, unsigned rn, std::uint32_t imm12) {
    return 0xE3800000u | (rn << 16) | (rd << 12) | imm12;
}
// mrc/mcr pN, opc1, rt, crn, crm, opc2
constexpr std::uint32_t mrc(unsigned cp, unsigned opc1, unsigned rt, unsigned crn, unsigned crm, unsigned opc2) {
    return 0xEE100010u | (opc1 << 21) | (crn << 16) | (rt << 12) | (cp << 8) | (opc2 << 5) | crm;
}
constexpr std::uint32_t mcr(unsigned cp, unsigned opc1, unsigned rt, unsigned crn, unsigned crm, unsigned opc2) {
    return 0xEE000010u | (opc1 << 21) | (crn << 16) | (rt << 12) | (cp << 8) | (opc2 << 5) | crm;
}
constexpr std::uint32_t kUdf = 0xE7F000F0u;       // udf #0: permanently undefined
constexpr std::uint32_t kSvc = 0xEF000000u;       // svc #0
constexpr std::uint32_t kSmc = 0xE1600070u;       // smc #0
constexpr std::uint32_t kMovsPcLr = 0xE1B0F00Eu;  // movs pc, lr: return from und, svc, smc
constexpr std::uint32_t kSubsPcLr4 =
    0xE25EF004u;  // subs pc, lr, #4: return from irq, fiq; from a data abort, skipping the instruction
constexpr std::uint32_t kCpsieI = 0xF1080080u;  // cpsie i
constexpr std::uint32_t kCpsieF = 0xF1080040u;  // cpsie f
constexpr std::uint32_t kModeMask = 0x1F, kFiq = 0x11, kIrq = 0x12, kSvcMode = 0x13, kMon = 0x16, kAbt = 0x17,
                        kUnd = 0x1B;
// Thumb-2 movw/movt (encodings T3/T1) as the word holding both halves.
constexpr std::uint32_t t2_mov16(std::uint32_t first, unsigned rd, std::uint32_t imm16) {
    return thumb(first | (((imm16 >> 11) & 1) << 10) | (imm16 >> 12),
                 (((imm16 >> 8) & 7) << 12) | (rd << 8) | (imm16 & 0xFF));
}
constexpr std::uint32_t t2_movw(unsigned rd, std::uint32_t imm16) { return t2_mov16(0xF240, rd, imm16); }
constexpr std::uint32_t t2_movt(unsigned rd, std::uint32_t imm16) { return t2_mov16(0xF2C0, rd, imm16); }

constexpr std::uint32_t kRamSize = 0x10000, kDevice = 0xE0000000;

struct Call {
    std::uint32_t pc = 0;
    Addr addr = 0;
    unsigned size = 0;
    bool write = false;
    std::uint32_t value = 0;
    bool operator==(const Call&) const = default;
};

// Offset 0x10 takes writes, offset 0x21 reads as 0x5A. A write to 0x30 is a bug in the
// device (it throws something that is not UnmappedOffset); a write to 0x34 stops the run
// the way a device does when the guest asks for something it cannot do. Nothing else
// is modelled.
struct TestDevice : Device {
    Diagnostics* diag = nullptr;
    std::vector<Call> calls;         // pc unused
    std::function<void()> on_write;  // called for each write to 0x10, if set
    std::function<void()> on_read;   // and for each read
    const char* name() const override { return "test device"; }
    std::uint32_t read(Addr offset, unsigned size) override {
        if (offset != 0x21)
            throw UnmappedOffset("test device", offset);
        calls.push_back({0, offset, size, false, 0x5A});
        if (on_read)
            on_read();
        return 0x5A;
    }
    void write(Addr offset, unsigned size, std::uint32_t value) override {
        if (offset == 0x30)
            throw std::runtime_error("test device bug");
        if (offset == 0x34) {
            diag->stop("guest failure", "test device: asked to stop");
            return;
        }
        if (offset != 0x10)
            throw UnmappedOffset("test device", offset);
        calls.push_back({0, offset, size, true, value});
        if (on_write)
            on_write();
    }
};

struct Recorder : BusObserver {
    Diagnostics& diag;
    std::vector<Call> seen;
    explicit Recorder(Diagnostics& d) : diag(d) {}
    void on_access(std::uint32_t pc, Addr addr, unsigned size, bool write, std::uint32_t value) override {
        seen.push_back({pc, addr, size, write, value});
        diag.on_access(pc, addr, size, write, value);
    }
};

// RAM at 0 (where a core starts), the test device at 0xE0000000, nothing else.
struct Rig {
    Bus bus;
    Diagnostics diag;
    Recorder recorder{diag};
    std::shared_ptr<Ram> ram = std::make_shared<Ram>(kRamSize);
    std::shared_ptr<TestDevice> dev = std::make_shared<TestDevice>();
    ArmCore core;

    explicit Rig(unsigned index = 0) : core(index, bus, diag) {
        bus.map_ram(0, ram, 0, kRamSize, "ram");
        dev->diag = &diag;
        bus.map_device(kDevice, 0x100, dev);
        bus.set_observer(&recorder);
        core.map_ram(0, ram->bytes().data(), kRamSize);
        core.on_trace = [this](const std::string& what) { trace.push_back(what); };
    }
    Rig(const Rig&) = delete;
    Rig& operator=(const Rig&) = delete;
    Rig(Rig&&) = delete;
    Rig& operator=(Rig&&) = delete;
    ~Rig() = default;

    std::vector<std::string> trace;  // what the core said through on_trace
    bool traced(const char* text) const {
        return std::ranges::any_of(trace,
                                   [&](const std::string& line) { return line.find(text) != std::string::npos; });
    }
    std::uint32_t mode() const { return core.cpsr() & kModeMask; }
    // A system register of coprocessor 15, as the secure or the non-secure world has it.
    std::uint32_t cp15(unsigned opc1, unsigned crn, unsigned crm, unsigned opc2, bool secure_bank = true) const {
        return core.sysreg(15, opc1, crn, crm, opc2, secure_bank);
    }

    void load(std::uint32_t at, std::initializer_list<std::uint32_t> words) {
        for (std::uint32_t word : words) {
            CHECK(bus.write(at, 4, word));
            at += 4;
        }
    }
    std::uint32_t mem32(std::uint32_t addr) {
        std::uint32_t v = 0;
        CHECK(bus.read(addr, 4, v));
        return v;
    }
    bool said(const char* text) const { return diag.report().detail.find(text) != std::string::npos; }
};

// What a debugger does with a core: it stops before an instruction or an access, looks, and goes on.
TEST(arm_stops) {
    Rig rig;
    rig.load(0, {
                    add_imm(0, 0, 1),  // 00
                    add_imm(1, 1, 1),  // 04
                    ldr(3, 2, 0),      // 08: ldr r3, [r2]
                    str(1, 2, 4),      // 0C: str r1, [r2, #4]
                    b(0x10, 0),        // 10
                });
    rig.core.set_reg(2, 0x1000);
    std::vector<std::pair<ArmStopped::Why, std::uint32_t>> asked;
    bool stay = true;
    std::uint32_t at = 0;
    rig.core.on_stop = [&](const ArmStopped& s) {
        asked.emplace_back(s.why, s.address);
        at = s.pc;
        return stay;
    };
    CHECK(rig.core.run(7).cycles == 7);  // with its code translated already
    rig.core.set_stops({0x10, 4, 4});
    RunResult r = rig.core.run(100);
    using Why = ArmStopped::Why;
    CHECK(r.reason == StopReason::Budget && r.cycles == 2 && rig.core.pc() == 0x10 && rig.core.instructions() == 9);
    CHECK(asked.size() == 1 && asked[0] == std::pair(Why::Place, 0x10u) && at == 0x10);
    CHECK(rig.core.run(100).cycles == 0 && rig.core.pc() == 0x10 && asked.size() == 2);  // still there
    stay = false;
    CHECK(rig.core.step().cycles == 1 && rig.core.pc() == 0 && rig.core.step().cycles == 1 && rig.core.pc() == 4);
    CHECK(rig.core.run(5).cycles == 5 && rig.core.pc() == 4 && asked.size() == 5);  // nobody stops: it all counts
    stay = true;
    CHECK(rig.core.run(100).cycles == 0 && rig.core.reg(0) == 4 && rig.core.reg(1) == 3);
    // Memory: the access has not been made yet.
    rig.core.set_stops({});
    rig.core.watch_memory({{0x1004, 4, false, true}});
    asked.clear();
    CHECK(rig.core.run(100).cycles == 2 && rig.core.pc() == 0xC && rig.mem32(0x1004) == 3 && rig.core.reg(1) == 4);
    CHECK(asked.size() == 1 && asked[0] == std::pair(Why::Write, 0x1004u) && at == 0xC);
    stay = false;
    CHECK(rig.core.step().cycles == 1 && rig.mem32(0x1004) == 4);
    stay = true;
    rig.core.watch_memory({{0x1002, 1, true, false}});
    CHECK(rig.core.run(100).cycles == 3 && rig.core.pc() == 8 && asked.back() == std::pair(Why::Read, 0x1002u));
    rig.core.watch_memory({});
    CHECK(rig.core.run(100).cycles == 100 && !rig.diag.stopped());
    // In Thumb state, also in the middle of an IT block
    Rig other;
    other.load(0x100, {thumb(0x4280 /* cmp r0, r0 */, 0xBF04 /* itt eq */),
                       thumb(0x3101 /* addeq r1, #1 */, 0x3201 /* addeq r2, #1 */),
                       thumb(0x3301 /* adds r3, #1 */, 0xE7FE /* b . */)});
    other.core.set_reg(15, 0x101);
    other.core.set_stops({0x106});
    other.core.on_stop = [&](const ArmStopped&) { return stay; };
    CHECK(other.core.run(100).cycles == 3 && other.core.pc() == 0x106 && other.core.reg(1) == 1 &&
          other.core.reg(2) == 0);
    stay = false;
    CHECK(other.core.run(3).cycles == 3 && other.core.reg(2) == 1 && other.core.reg(3) == 1);
    // One step takes no interrupt, whatever it costs; the next run does.
    Rig late;
    late.load(0, {kCpsieI, add_imm(0, 0, 1), b(8, 8)});
    late.core.set_cost([](const ArmInstruction&) { return 5 * ArmCore::kParts; }, 0);
    late.core.step();
    late.core.set_irq(0, true);
    CHECK(late.core.step().cycles == 1 && late.core.pc() == 8 && late.core.clocks() == 10 && late.mode() == kSvcMode);
    late.core.run(1);
    CHECK(late.mode() == kIrq);
}

// Whoever wants to know of a crash gets it before the guest's vector, with the registers as they were.
TEST(arm_faults_told) {
    Rig rig;
    rig.load(0, {b(0, 0x100), b(4, 4)});
    rig.load(0x100, {add_imm(5, 5, 7), kUdf});
    std::vector<std::uint32_t> told;
    rig.core.on_fault = [&](const ArmCore::Fault& f) {
        told = {static_cast<std::uint32_t>(f.why), f.pc, rig.core.reg(5), rig.mode()};
        rig.core.end_run();
    };
    rig.core.run(100);
    CHECK(told == std::vector<std::uint32_t>({0, 0x104, 7, kSvcMode}));
    CHECK(rig.mode() == kUnd && rig.core.pc() == 4);
    rig.core.set_wide_reg(3, 0x1122'3344'5566'7788);
    rig.core.set_fpscr(0x0100'0000);
    CHECK(rig.core.wide_reg(3) == 0x1122'3344'5566'7788 && rig.core.fpscr() == 0x0100'0000);
}

// What the core takes, in its own clocks: here two for any instruction and 50 to read a device,
// but not one of its private ones. A run lasts so many clocks, with those that it waited.
TEST(arm_clocks) {
    const ArmCost two = [](const ArmInstruction&) { return 2 * ArmCore::kParts; };
    const ArmCost three = [](const ArmInstruction&) { return 3 * ArmCore::kParts; };
    const auto ldrb = [](unsigned rt, unsigned rn) { return 0xE5D0'0021u | rn << 16 | rt << 12; };
    Rig rig;
    rig.bus.map_device(0x1A00'0000, 0x100, rig.dev);
    rig.load(0, {ldrb(2, 1), ldrb(3, 4), add_imm(0, 0, 1), b(0xC, 0)});
    rig.core.set_reg(1, kDevice);
    rig.core.set_reg(4, 0x1A00'0000);
    rig.core.run(8);
    CHECK(rig.core.clocks() == 8 && rig.core.reg(0) == 2);  // one each, until it is told
    rig.core.set_cost(two, 50);
    CHECK(rig.core.clocks() == 8);
    rig.core.run(1);
    CHECK(rig.core.clocks() == 8 + 52 && rig.core.instructions() == 9);
    rig.core.run(6);
    CHECK(rig.core.clocks() == 8 + 58);
    const RunResult r = rig.core.run(200);  // 52, 110, 168, 226: more than 200
    CHECK(r.reason == StopReason::Budget && r.cycles == 13 && rig.core.instructions() == 25 &&
          rig.core.clocks() == 66 + 226);
    CHECK(rig.core.reg(2) == 0x5A && rig.core.reg(0) == 6);
    CHECK(rig.core.run(6).cycles == 3 && rig.core.run(56).cycles == 3);                  // two more after the read
    CHECK(rig.core.run(1).cycles == 1 && rig.core.run_to_branch(56, 200).cycles == 4 &&  // and to the branch
          !rig.diag.stopped());

    // A write does not wait. What it changes: a read from then on, an instruction from the next run on.
    Rig other;
    other.dev->on_write = [&] { other.core.set_cost(three, 0); };
    other.load(0, {0xE581'0010u /* str r0, [r1, #0x10] */, ldrb(2, 1), b(8, 8)});
    other.core.set_reg(1, kDevice);
    other.core.set_cost(two, 50);
    CHECK(other.core.run(4).cycles == 2 && other.core.clocks() == 4);
    CHECK(other.core.run(6).cycles == 2 && other.core.clocks() == 4 + 6);

    // The performance monitor's cycles are these; its instructions are not, and a move of cp15 is none for it.
    const auto w = [](unsigned rt, unsigned crm, unsigned opc2) { return mcr(15, 0, rt, 9, crm, opc2); };
    const auto get = [](unsigned rt, unsigned crm, unsigned opc2) { return mrc(15, 0, rt, 9, crm, opc2); };
    Rig seen;
    seen.load(0, {mov_imm(0, 0), w(0, 12, 5), mov_imm(0, 0x68), w(0, 13, 1), 0xE3E0'0000u /* mvn r0, #0 */, w(0, 12, 1),
                  mov_imm(0, 1), w(0, 12, 0), get(5, 13, 0), get(6, 13, 2), ldrb(2, 1), get(7, 13, 0), get(8, 13, 2),
                  b(0x34, 0x34)});
    seen.core.set_reg(1, kDevice);
    seen.core.set_cost(two, 50);
    for (int n = 0; n < 14; n++)
        seen.core.run(1);
    CHECK(!seen.diag.stopped() && seen.core.reg(7) - seen.core.reg(5) == 3 * 2 + 50 &&
          seen.core.reg(8) - seen.core.reg(6) == 1);
}

// Instructions that take different times. A run ends after the one with which its clocks are over, and
// what comes when does not depend on how long the runs are.
// What each instruction reads and writes, for its timing.
TEST(arm_steps) {
    using K = ArmKind;
    constexpr std::uint32_t f = ArmStep::kFlags;
    const auto regs = [](std::initializer_list<unsigned> l) {
        std::uint32_t v = 0;
        for (unsigned n : l)
            v |= 1u << n;
        return v;
    };
    const auto is = [](const ArmStep& s, K kind, std::uint32_t reads, std::uint32_t late, std::uint32_t writes,
                       std::uint32_t base = 0) {
        return s.kind == kind && s.reads == reads && s.late == late && s.writes == writes && s.base == base;
    };
    const auto arm = [](std::uint32_t code) { return arm_step(code, ArmCode::Arm, 0x1000); };
    const auto t16 = [](std::uint32_t code) { return arm_step(code, ArmCode::Thumb16, 0x1000); };
    const auto t32 = [](std::uint32_t code) { return arm_step(code, ArmCode::Thumb32, 0x1000); };
    CHECK(is(arm(0xE082'2003), K::Alu, regs({2, 3}), 0, regs({2})));  // add r2, r2, r3
    CHECK(is(arm(0xE092'2103), K::Alu, regs({2, 3}), 0, regs({2}) | f) && arm(0xE092'2103).shifted == regs({3}) &&
          arm(0xE082'2003).shifted == 0);  // adds r2, r2, r3, lsl #2
    CHECK(is(arm(0xE1A0'2315), K::Alu, regs({3, 5}), 0, regs({2})) &&
          arm(0xE1A0'2315).shifted == regs({3, 5}));  // lsl r2, r5, r3
    CHECK(is(arm(0xE1A0'2105), K::Alu, regs({5}), 0, regs({2})) &&
          arm(0xE1A0'2105).shifted == 0);  // lsl r2, r5, #2: nothing after it
    CHECK(is(arm(0xE6EF'2075), K::Alu, regs({5}), 0, regs({2})) &&
          arm(0xE6EF'2075).shifted == regs({5}));                         // uxtb r2, r5
    CHECK(is(arm(0x0285'2001), K::Alu, regs({2, 5}) | f, 0, regs({2})));  // addeq r2, r5, #1: r2 may stay
    CHECK(is(arm(0xE150'0002), K::Alu, regs({0, 2}), 0, f));              // cmp r0, r2
    CHECK(is(arm(0xE022'6695), K::Multiply, regs({5, 6}), 0, regs({2})) ||
          is(arm(0xE022'6695), K::Multiply, regs({5, 6}), regs({6}), regs({2})));               // mla r2, r5, r6, r6
    CHECK(is(arm(0xE083'2695), K::MultiplyLong, regs({5, 6}), 0, regs({2, 3})));                // umull r2, r3, r5, r6
    CHECK(is(arm(0xE4D1'3001), K::Load, regs({1}), 0, regs({3}), regs({1})));                   // ldrb r3, [r1], #1
    CHECK(is(arm(0xE1D1'30D4), K::LoadSigned, regs({1}), 0, regs({3})));                        // ldrsb r3, [r1, #4]
    CHECK(is(arm(0xE162'0685), K::MultiplyHalves, regs({5, 6}), 0, regs({2})));                 // smulbb r2, r5, r6
    CHECK(is(arm(0xE580'3004), K::Store, regs({0}), regs({3}), 0));                             // str r3, [r0, #4]
    CHECK(is(arm(0xE92D'4070), K::StoreMany, regs({13}), regs({4, 5, 6, 14}), 0, regs({13})));  // push {r4-r6, lr}
    CHECK(arm(0xE92D'4070).registers == 4 && arm(0xE8BD'8070).ends &&
          arm(0xE8BD'8070).registers == 4);                                                      // pop {r4-r6, pc}
    CHECK(arm(0xEAFF'FFFE).goes && arm(0xEAFF'FFFE).next == 0x1000 && !arm(0xEAFF'FFFE).thumb);  // b .
    CHECK(arm(0x1AFF'FFFB).goes && arm(0x1AFF'FFFB).next == 0xFF4);    // bne, back: likely taken
    CHECK(!arm(0x1A00'0002).goes && arm(0x1A00'0002).next == 0x1004);  // bne, on: likely not
    CHECK(arm(0xFA00'0000).goes && arm(0xFA00'0000).thumb && arm(0xFA00'0000).next == 0x1008);  // blx to Thumb
    CHECK(arm(0xE12F'FF1E).ends && arm(0xE12F'FF1E).reads == regs({14}));                       // bx lr
    CHECK(is(arm(0xEE1D'2F70), K::Coprocessor, 0, 0, regs({2})));  // mrc p15, 0, r2, c13, c0, 3
    const ArmStep add = arm(0xEE30'0A20);
    const ArmStep mla = arm(0xEE40'0AA1);
    const ArmStep load = arm(0xED94'4B02);
    const ArmStep many = arm(0xEC94'4B08);
    const ArmStep quad = arm(0xF240'8DE2);
    CHECK(add.kind == K::FloatAdd && add.reads_f == 3 && add.writes_f == 1);  // vadd.f32 s0, s0, s1
    CHECK(mla.kind == K::FloatMultiplyAdd && mla.reads_f == 0xA && mla.late_f == 2 &&
          mla.writes_f == 2);                                                                // vmla.f32 s1, s1, s3
    CHECK(load.kind == K::FloatLoad && load.reads == regs({4}) && load.writes_f == 0x300);   // vldr d4, [r4, #8]
    CHECK(many.kind == K::FloatLoadMany && many.registers == 8 && many.writes_f == 0xFF00);  // vldmia r4, {d4-d7}
    CHECK(quad.kind == K::VectorFloatAddQ && quad.reads_f == 0xFFull << 32 &&
          quad.writes_f == 0xFull << 48);                                                     // vadd.f32 q12, q8, q9
    CHECK(is(t16(0x18D2), K::Alu, regs({2, 3}), 0, regs({2}) | f) && t16(0x18D2).size == 2);  // adds r2, r2, r3
    CHECK(is(t16(0xB570), K::StoreMany, regs({13}), regs({4, 5, 6, 14}), 0, regs({13})));     // push {r4-r6, lr}
    CHECK(t16(0xD1FB).goes && t16(0xD1FB).next == 0xFFA && t16(0xD1FB).thumb);                // bne
    CHECK(is(t32(0xF851'2B04), K::Load, regs({1}), 0, regs({2}), regs({1})));                 // ldr r2, [r1], #4
    CHECK(is(t32(0xF8C1'0010), K::Store, regs({1}), regs({0}), 0));                           // str.w r0, [r1, #0x10]
    CHECK(t32(0xF000'F800).kind == K::Call && t32(0xF000'F800).next == 0x1004 &&
          t32(0xF000'F800).writes == regs({14}));  // bl
    const ArmStep same = t32(0xEF40'8DE2);
    CHECK(same.kind == quad.kind && same.reads_f == quad.reads_f && same.writes_f == quad.writes_f);
    CHECK(arm(0xF2A1'0550).kind == K::VectorShift);  // vshl.i32 q0, q0, #1

    // Where they load from and store to.
    const auto goes_to = [](const ArmStep& s, unsigned base, unsigned bytes, std::int32_t offset, std::int32_t moves) {
        return s.place.base == base && s.place.bytes == bytes && s.place.offset == offset && s.place.moves == moves;
    };
    CHECK(goes_to(arm(0xE580'3004), 0, 4, 4, 0) && arm(0xE580'3004).address == 0x1000);     // str r3, [r0, #4]
    CHECK(goes_to(arm(0xE4D1'3001), 1, 1, 0, 1) && goes_to(arm(0xE1D1'30D4), 1, 1, 4, 0));  // ldrb, after it; ldrsb
    CHECK(goes_to(arm(0xE52D'E004), 13, 4, -4, -4));                                        // str lr, [sp, #-4]!
    CHECK(goes_to(arm(0xE92D'4070), 13, 16, -16, -16) && goes_to(t16(0xB570), 13, 16, -16, -16));  // push {r4-r6, lr}
    CHECK(goes_to(arm(0xE8BD'8070), 13, 16, 0, 16) && goes_to(load, 4, 8, 8, 0));            // pop; vldr d4, [r4, #8]
    CHECK(goes_to(t32(0xF851'2B04), 1, 4, 0, 4) && goes_to(t32(0xF8C1'0010), 1, 4, 16, 0));  // ldr.w, after it; str.w
    CHECK(arm(0xE791'2003).place.base == ArmPlace::kUnknown);                                // ldr r2, [r1, r3]
}

// What a core remembers of an instruction.
TEST(arm_ways_known) {
    using K = ArmWay::Kind;
    const auto is = [](const ArmWay& w, K kind, std::uint32_t to = 0, bool link = false, bool wide = false) {
        return w.kind == kind && w.to == to && w.link == link && w.wide == wide;
    };
    const auto arm = [](std::uint32_t code) { return arm_way(code, ArmCode::Arm, 0x1000); };
    const auto t16 = [](std::uint32_t code) { return arm_way(code, ArmCode::Thumb16, 0x1000); };
    const auto t32 = [](std::uint32_t code) { return arm_way(code, ArmCode::Thumb32, 0x1000); };
    CHECK(is(arm(0xEAFF'FFFE), K::Branch, 0x1000));                               // b .
    CHECK(is(arm(0x1A00'0002), K::Branch, 0x1010));                               // bne, on
    CHECK(is(arm(0x1AFF'FFFB), K::Branch, 0xFF4));                                // bne, back
    CHECK(is(arm(0x0B00'0000), K::Branch, 0x1008, true));                         // bleq
    CHECK(is(arm(0xFB00'0000), K::Branch, 0x100B, true));                         // blx to Thumb, half a word on
    CHECK(is(arm(0xE12F'FF1E), K::Indirect));                                     // bx lr
    CHECK(is(arm(0xE12F'FF33), K::Indirect, 0, true));                            // blx r3
    CHECK(is(arm(0xE8BD'8070), K::Indirect));                                     // pop {r4-r6, pc}
    CHECK(is(arm(0xE59F'F004), K::Indirect));                                     // ldr pc, [pc, #4]
    CHECK(is(arm(0xE1B0'F00E), K::Indirect));                                     // movs pc, lr
    CHECK(is(arm(0xF8BD'0A00), K::Indirect));                                     // rfeia sp!
    CHECK(is(arm(0xF57F'F06F), K::Barrier));                                      // isb
    CHECK(is(arm(0xF57F'F04F), K::Barrier) && is(arm(0xF57F'F05F), K::Barrier));  // dsb, dmb
    CHECK(is(arm(0xEE07'0F95), K::Barrier) && is(arm(0xEE07'0F9A), K::Barrier) &&
          is(arm(0xEE07'0FBA), K::Barrier));  // the older forms
    CHECK(is(arm(0xF57F'F01F), K::None));     // clrex
    CHECK(is(arm(0xEE07'0F15), K::None));     // mcr p15, 0, r0, c7, c5, 0
    CHECK(is(arm(0xEF00'0000), K::None) && is(arm(0xE160'0070), K::None) &&
          is(arm(0xE7F0'00F0), K::None));                                            // svc, smc, udf: exceptions
    CHECK(is(arm(0xE082'2003), K::None) && is(arm(0xE320'F003), K::None));           // add, wfi
    CHECK(is(t16(0xD1FB), K::Branch, 0xFFB) && is(t16(0xD001), K::Branch, 0x1007));  // bne, beq
    CHECK(is(t16(0xB10E), K::Branch, 0x1007));                                       // cbz r6
    CHECK(is(t16(0xE7FE), K::Branch, 0x1001));                                       // b .
    CHECK(is(t16(0x4770), K::Indirect) && is(t16(0x4798), K::Indirect, 0, true));    // bx lr, blx r3
    CHECK(is(t16(0xBD10), K::Indirect) && is(t16(0x46F7), K::Indirect));             // pop {r4, pc}; mov pc, lr
    CHECK(is(t16(0xDF00), K::None) && is(t16(0xDE00), K::None) && is(t16(0xBF0C), K::None));  // svc, udf, ite
    CHECK(is(t32(0xF000'F800), K::Branch, 0x1005, true, true));                               // bl
    CHECK(is(t32(0xF000'E800), K::Branch, 0x1004, true, true));                               // blx to ARM
    CHECK(is(t32(0xF000'B800), K::Branch, 0x1005, false, true));                              // b.w
    CHECK(is(t32(0xF000'8002), K::Branch, 0x1009, false, true));                              // beq.w
    CHECK(is(t32(0xE8D0'F001), K::Indirect, 0, false, true));                                 // tbb [r0, r1]
    CHECK(is(t32(0xE8BD'8010), K::Indirect, 0, false, true));                                 // pop.w {r4, pc}
    CHECK(is(t32(0xE9BD'C000), K::Indirect, 0, false, true));                                 // rfeia sp!
    CHECK(is(t32(0xF3DE'8F04), K::Indirect, 0, false, true));                                 // subs pc, lr, #4
    CHECK(is(t32(0xF3BF'8F6F), K::Barrier, 0, false, true) &&
          is(t32(0xF3BF'8F5F), K::Barrier, 0, false, true));                // isb, dmb
    CHECK(is(t32(0xF3BF'8F2F), K::None) && is(t32(0xF851'2B04), K::None));  // clrex, ldr
}

// What a core remembers, from the oldest to the last.
std::vector<ArmWay> remembered(const ArmCore& core) {
    const ArmWays w = core.ways();
    std::vector<ArmWay> list;
    for (unsigned n = 1; n <= w.all.size(); n++) {
        if (const ArmWay& one = w.all[(w.last + n) % w.all.size()]; one.kind != ArmWay::Kind::None)
            list.push_back(one);
    }
    return list;
}

TEST(arm_ways_remembered) {
    using K = ArmWay::Kind;
    const auto same = [](const ArmWay& w, K kind, std::uint32_t from, std::uint32_t to, bool taken, bool link = false,
                         bool wide = false) {
        return w.kind == kind && w.from == from && w.to == to && w.taken == taken && w.link == link && w.wide == wide;
    };
    // The same however the run is cut.
    for (const std::uint64_t cut : {1000u, 1u, 2u, 3u, 5u}) {
        Rig rig;
        rig.core.set_watch(true);
        rig.load(0, {b(0, 0x20)});               // not remembered: watch_ways comes later
        rig.load(0x20, {mov_imm(0, 2),           // 20
                        0xE250'0001u,            // 24: subs r0, r0, #1
                        0x1AFF'FFFDu,            // 28: bne 0x24    taken, then not
                        0xEB00'0034u,            // 2C: bl 0x104
                        0xF57F'F06Fu,            // 30: isb
                        0xE59F'F000u,            // 34: ldr pc, [pc]
                        0,                       // 38
                        0x201});                 // 3C: Thumb code at 0x200
        rig.load(0x104, {0x012F'FF1Eu,           // 104: bxeq lr
                         bx(14)});               // not reached
        rig.load(0x200, {thumb(0x2101, 0xB101),  // 200: movs r1, #1; 202: cbz r1, 0x206   not taken
                         thumb(0xF000, 0xF802),  // 204: bl 0x20C
                         thumb(0xE7FE, 0xBF00),  // 208: b .
                         thumb(0xBF18, 0x4770),  // 20C: it ne; 20E: bxne lr                taken, as r1 is not 0
                         thumb(0xBF00, 0xBF00)});
        CHECK(rig.core.run(1).cycles == 1 && remembered(rig.core).empty() && !rig.core.ways().on);
        rig.core.watch_ways(true);
        CHECK(rig.core.ways().on && remembered(rig.core).empty());
        for (std::uint64_t gone = 0; gone < 14; gone += cut)
            CHECK(rig.core.run(std::min<std::uint64_t>(cut, 14 - gone)).reason == StopReason::Budget);
        CHECK(!rig.diag.stopped() && rig.core.pc() == 0x208 && rig.core.ways().on);
        const std::vector<ArmWay> w = remembered(rig.core);
        CHECK(w.size() == 9);
        CHECK(same(w[0], K::Branch, 0x28, 0x24, true) && same(w[1], K::Branch, 0x28, 0x24, false));
        CHECK(same(w[2], K::Branch, 0x2C, 0x104, true, true) && same(w[3], K::Indirect, 0x104, 0x30, true));
        CHECK(same(w[4], K::Barrier, 0x30, 0x34, true) && same(w[5], K::Indirect, 0x34, 0x201, true));
        CHECK(same(w[6], K::Branch, 0x203, 0x207, false));
        CHECK(same(w[7], K::Branch, 0x205, 0x20D, true, true, true) && same(w[8], K::Indirect, 0x20F, 0x209, true));

        // Thirty-two of them; then it stops, and keeps them; and begins again.
        rig.core.run(40);
        CHECK(remembered(rig.core).size() == 32 && same(remembered(rig.core)[0], K::Branch, 0x209, 0x209, true));
        rig.core.watch_ways(false);
        const std::vector<ArmWay> kept = remembered(rig.core);
        rig.core.run(3);
        CHECK(!rig.core.ways().on && remembered(rig.core) == kept);
        rig.core.watch_ways(true);
        rig.core.run(3);
        CHECK(remembered(rig.core).size() == 3);
    }

    // One that is not taken goes on: bxne with the flags the other way, in ARM and in an IT block.
    Rig rig;
    rig.core.set_watch(true);
    rig.core.watch_ways(true);
    rig.load(0, {0xE150'0000u /* cmp r0, r0 */, 0x112F'FF1Eu /* bxne lr */, 0xFA00'003Cu /* blx 0x100 */});
    rig.load(0x100, {thumb(0xBF18, 0x4770) /* it ne; bxne lr */, thumb(0xE7FE, 0xBF00)});
    CHECK(rig.core.run(5).cycles == 5 && rig.core.pc() == 0x104);
    const std::vector<ArmWay> w = remembered(rig.core);
    CHECK(w.size() == 3 && same(w[0], K::Indirect, 4, 8, false) && same(w[1], K::Branch, 8, 0x101, true, true) &&
          same(w[2], K::Indirect, 0x103, 0x105, false));
}

// An exception is the last thing remembered, with where the program was to go on.
TEST(arm_ways_end_with_an_exception) {
    using K = ArmWay::Kind;
    struct Case {
        std::uint32_t instruction, vector, back;
        unsigned number;
    };
    for (const Case& c : {Case{kUdf, 0x04, 0x104, 1}, Case{kSvc, 0x08, 0x108, 2}, Case{ldr(0, 5, 0), 0x10, 0x104, 4},
                          Case{0xE895'8001u /* ldm r5, {r0, pc} */, 0x10, 0x104, 4}}) {
        Rig rig;
        rig.core.set_watch(true);
        rig.load(0, {b(0, 0x40)});
        for (std::uint32_t at = 4; at < 0x20; at += 4)
            rig.load(at, {b(at, 0x80)});
        // The first MiB as it is, and nothing else: sections, domain 0 open to all
        rig.load(0x4000, {0x0000'0C02u});
        rig.load(0x40, {movw(0, 0x4000), mcr(15, 0, 0, 2, 0, 0), mov_imm(0, 1), mcr(15, 0, 0, 3, 0, 0),
                        mrc(15, 0, 0, 1, 0, 0), orr_imm(0, 0, 1), mcr(15, 0, 0, 1, 0, 0), movw(0, 0x77),
                        mcr(15, 0, 0, 13, 0, 1), movw(5, 0), movt(5, 0x4000), b(0x6C, 0x100)});
        rig.load(0x80, {b(0x80, 0x84), b(0x84, 0x84)});
        rig.load(0x100, {b(0x100, 0x104), c.instruction, b(0x108, 0x108)});
        rig.core.run(1);
        rig.core.watch_ways(true);
        rig.core.run(16);
        CHECK(!rig.diag.stopped() && rig.core.pc() == 0x84 && !rig.core.ways().on);
        const std::vector<ArmWay> w = remembered(rig.core);
        CHECK(w.size() == 3 && w[0].from == 0x6C && w[1].from == 0x100 && w[1].to == 0x104 && w[1].taken &&
              w[1].space == 0x77);
        CHECK(w[2].kind == K::Exception && w[2].exception == c.number && w[2].from == c.back && w[2].to == c.vector &&
              w[2].taken && w[2].space == 0x77);
    }
    // An interrupt right behind a branch: that went where the interrupt found it.
    Rig rig;
    rig.core.set_watch(true);
    rig.load(0, {kCpsieI, b(4, 0x200)});
    rig.load(0x18, {b(0x18, 0x18)});
    rig.load(0x200, {b(0x200, 0x200)});
    rig.core.watch_ways(true);
    rig.core.run(2);
    rig.core.set_irq(0, true);
    rig.core.run(2);
    const std::vector<ArmWay> w = remembered(rig.core);
    CHECK(w.size() == 2 && w[0].from == 4 && w[0].to == 0x200 && w[0].taken);
    CHECK(w[1].kind == K::Exception && w[1].exception == 5 && w[1].from == 0x200 && w[1].to == 0x18);

    // Two cores, each with its own.
    Rig two;
    ArmCore other(1, two.bus, two.diag, &two.core);
    other.map_ram(0, two.ram->bytes().data(), kRamSize);
    two.core.set_watch(true);
    two.load(0, {b(0, 0)});
    other.watch_ways(true);
    two.core.run(4);
    other.run(3);
    CHECK(remembered(two.core).empty() && remembered(other).size() == 3);
    other.reset();
    CHECK(remembered(other).empty() && !other.ways().on);
}

// The floating-point flags that somebody waits for.
TEST(arm_float_flags_told) {
    constexpr std::uint32_t kDivide = 0xEE80'0A81u;  // vdiv.f32 s0, s1, s2
    Rig rig;
    rig.core.set_watch(true);
    std::vector<std::uint32_t> told;
    std::vector<std::uint32_t> at;
    rig.core.on_float = [&](std::uint32_t flags) {
        told.push_back(flags);
        rig.core.set_irq(0, true);
        rig.core.watch_float(0);
    };
    rig.load(0x18, {b(0x18, 0x18)});
    rig.load(0, {b(0, 0x40)});
    rig.load(0x40, {mov_imm(3, 0), 0xE3A0'060Fu /* mov r0, #0xF00000 */, mcr(15, 0, 0, 1, 0, 2),
                    mov_imm(0, 0x101) /* 0x40000000 */, 0xEEE8'0A10u /* vmsr fpexc, r0 */, movw(1, 0), movt(1, 0x3F80),
                    0xEE00'1A90u /* vmov s1, r1: 1.0 */, mov_imm(2, 0), 0xEE01'2A10u /* vmov s2, r2: 0 */, kCpsieI,
                    kDivide, add_imm(3, 3, 1), b(0x74, 0x74)});
    rig.core.run(12);
    CHECK(rig.core.pc() == 0x6C);
    CHECK(rig.core.watch_float(0x1D) == 0);  // everything but a division by zero
    rig.core.run(1);
    CHECK(told.empty() && rig.core.watch_float(0x9F) == 2);  // it is there already
    rig.core.set_reg(15, 0x6C);
    rig.core.run(6);
    CHECK((told == std::vector<std::uint32_t>{2}) && rig.mode() == kIrq && rig.core.pc() == 0x18);  // and told of once
    rig.core.set_irq(0, false);

    // The flags that the program itself writes, and what vectors do when they saturate.
    Rig flags;
    flags.core.set_watch(true);
    flags.core.on_float = [&](std::uint32_t f) { told.push_back(f); };
    flags.load(0, {0xE3A0'060Fu, mcr(15, 0, 0, 1, 0, 2), mov_imm(0, 0x101), 0xEEE8'0A10u, mov_imm(0, 0x10),
                   0xEEE1'0A10u /* vmsr fpscr, r0 */, mov_imm(0, 0), 0xEEE1'0A10u,
                   0xF3C7'0E1Fu /* vmov.i8 d16, #0xFF */, 0xF340'00B0u /* vqadd.u8 d16, d16, d16 */, b(0x28, 0x28)});
    told.clear();
    CHECK(flags.core.watch_float(0x0800'0010) == 0);
    flags.core.run(8);
    CHECK((told == std::vector<std::uint32_t>{0x10}));
    flags.core.run(4);
    CHECK((told == std::vector<std::uint32_t>{0x10, 0x0800'0000}) && !flags.diag.stopped());
}

// Singles give the same numbers and flags whether "inexact" was there before, when the host's own instructions may do
// them, or not.
TEST(arm_singles_alike) {
    constexpr std::uint32_t kIn = 0x4000;
    constexpr std::uint32_t kOut = 0x8000;
    constexpr std::uint32_t kCases = 256;
    constexpr std::uint32_t kInexact = 0x10;
    constexpr std::uint32_t kSpecial[] = {0,           0x8000'0000, 0x3F80'0000, 0xBF80'0000, 0x0080'0000, 0x8080'0000,
                                          0x7F7F'FFFF, 0xFF7F'FFFF, 0x0000'0001, 0x807F'FFFF, 0x7F80'0000, 0xFF80'0000,
                                          0x7FC0'0000, 0xFFC1'2345, 0x7F80'0001, 0x4000'0000, 0x4040'0000, 0x7E00'0000,
                                          0x7E80'0000, 0x7F00'0000, 0x0100'0000, 0x2000'0000};
    std::uint32_t seed = 12345;
    const auto random = [&seed] {
        seed = seed * 1664525 + 1013904223;
        return seed >> 8 ^ seed << 13;
    };
    std::vector<std::uint32_t> in;
    for (std::uint32_t i = 0; i < kCases * 12; i++) {
        const std::uint32_t ordinary = (random() & 0x807F'FFFF) | (112 + random() % 32) << 23;
        // A quarter of the cases has ordinary numbers only, one has some of the others, one many, and one any bits at
        // all.
        const unsigned kind = i / 12 % 4;
        if (kind == 3) {
            in.push_back(random());
        } else {
            in.push_back(random() % 8 < kind * 2 ? kSpecial[random() % std::size(kSpecial)] : ordinary);
        }
    }
    const auto results = [&in](std::uint32_t code, std::uint32_t fpscr) {
        Rig rig;
        rig.load(0, {0xE3A0'060F, 0xEE01'0F50, 0xE3A0'0101, 0xEEE8'0A10,  // vmsr fpexc, #0x40000000
                     0xE3A0'0901, 0xE3A0'1902, 0xE3A0'2C01,               // r0 = kIn, r1 = kOut, r2 = kCases
                     0xEEE1'4A10, 0xEE80'5B10, 0xF300'1D10,  // vmsr fpscr, r4; vdup.32 d0, r5; vmul.f32 d1, d0, d0
                     0xECB0'2B0C, code, 0xECA1'6B04,
                     0xEEF1'3A10,  // vldmia r0!, {d2-d7}; the code; vstmia r1!, {d6-d7}; vmrs r3, fpscr
                     0xE481'3004, 0xE252'2001, 0x1AFF'FFF5, 0xEAFF'FFFE});  // str r3, [r1], #4; subs r2, #1; bne
        for (std::uint32_t i = 0; i < in.size(); i++)
            rig.load(kIn + 4 * i, {in[i]});
        rig.core.set_reg(4, fpscr);
        rig.core.set_reg(5, fpscr & kInexact
                                ? 0x3F80'0001
                                : 0x3F80'0000);  // whose square is inexact, or not: vectors have flags of their own
        rig.core.run(7 + kCases * 10 + 1);
        CHECK(rig.core.pc() == 0x44 && !rig.diag.stopped());
        std::vector<std::uint32_t> out;
        out.reserve(kCases * 5);
        for (std::uint32_t i = 0; i < kCases * 5; i++)
            out.push_back(rig.mem32(kOut + 4 * i) | (i % 5 == 4 ? kInexact : 0));
        return out;
    };
    // On q1, q2 and q3, or d2, d4 and d6, or s4, s8 and s12: vadd, vsub, vmul, vmla, vmls; those with a scalar; vrecps,
    // vrsqrts, vrecpe, vrsqrte; those of the VFP.
    for (std::uint32_t code : {0xF202'6D44u, 0xF222'6D44u, 0xF302'6D54u, 0xF202'6D54u, 0xF222'6D54u, 0xF202'6D04u,
                               0xF302'6D14u, 0xF202'6D14u, 0xF3A2'6964u, 0xF3A2'6145u, 0xF3A2'6544u, 0xF2A2'6964u,
                               0xF2A2'6164u, 0xF2A2'6565u, 0xF202'6F54u, 0xF222'6F54u, 0xF202'6F14u, 0xF3BB'6542u,
                               0xF3BB'65C2u, 0xF3BB'6502u, 0xF3BB'6582u, 0xEE32'6A04u, 0xEE32'6A44u, 0xEE22'6A04u,
                               0xEE22'6A44u, 0xEE02'6A04u, 0xEE02'6A44u, 0xEE12'6A44u, 0xEE12'6A04u}) {
        for (std::uint32_t mode :
             {0u, 0x0100'0000u /* flush to zero */, 0x0200'0000u /* default NaN */, 0x00C0'0000u /* towards 0 */}) {
            const std::vector<std::uint32_t> slow = results(code, mode);
            const std::vector<std::uint32_t> fast = results(code, mode | kInexact);
            for (std::size_t i = 0; i < slow.size(); i++) {
                if (slow[i] != fast[i]) {
                    std::printf("%08X mode %08X case %zu.%zu: %08X, not %08X\n", code, mode, i / 5, i % 5, fast[i],
                                slow[i]);
                    CHECK(false);
                }
            }
        }
    }
}

// The estimates of reciprocals and roots for every number they can tell apart, as the ARM manual calculates them.
TEST(arm_estimates) {
    constexpr std::uint32_t kIn = 0x4000;
    constexpr std::uint32_t kOut = 0x8000;
    constexpr std::uint32_t kFractions = 256;
    Rig rig;
    rig.load(0, {0xE3A0'060F, 0xEE01'0F50, 0xE3A0'0101, 0xEEE8'0A10,  // vmsr fpexc, #0x40000000
                 0xE3A0'0901, 0xE3A0'1902, 0xE3A0'2C02,               // r0 = kIn, r1 = kOut, r2 = 512
                 0xF460'0A8D, 0xF3FB'2560, 0xF3FB'45E0,               // vld1.32 {q8}, [r0]!; vrecpe.f32 q9, q8; vrsqrte
                 0xF441'2A8D, 0xF441'4A8D, 0xE252'2004, 0x1AFF'FFF8,  // vst1.32 {q9}, [r1]!; {q10}; subs r2, #4; bne
                 0xEAFF'FFFE});
    const auto number = [](std::uint32_t i) {  // both kinds of exponent, and what an estimate leaves out
        return (i < kFractions ? 0x3F80'7FFFu : 0x4000'0001u) + (i % kFractions << 15);
    };
    for (std::uint32_t i = 0; i < 2 * kFractions; i++)
        rig.load(kIn + 4 * i, {number(i)});
    rig.core.run(7 + 2 * kFractions / 4 * 7 + 1);
    CHECK(rig.core.pc() == 0x38 && !rig.diag.stopped());
    for (std::uint32_t i = 0; i < 2 * kFractions; i++) {
        const std::uint32_t exponent = number(i) >> 23;
        const std::uint32_t scaled = number(i) >> 15 & 0xFF;
        const std::uint32_t reciprocal = ((1u << 19) / ((0x100 | scaled) * 2 + 1) + 1) / 2;
        // An odd exponent leaves the number between 1/4 and 1/2, with a bit less of it.
        const std::uint32_t whole = (0x101 | (scaled & 0xFE)) * (exponent % 2 ? 1 : 2);
        std::uint32_t root = 512;
        while (whole * (root + 1) * (root + 1) < 1u << 28)
            root++;
        const std::uint32_t at = kOut + i / 4 * 32 + i % 4 * 4;
        CHECK(rig.mem32(at) == ((253 - exponent) << 23 | (reciprocal & 0xFF) << 15));
        CHECK(rig.mem32(at + 16) == ((380 - exponent) / 2 << 23 | ((root + 1) / 2 & 0xFF) << 15));
    }
}

// Clocks an instruction, as programs of our own took on a dev kit.
TEST(arm_costs_as_measured) {
    // The middle of a page full of the same few instructions, which end with a branch back when they are a loop.
    const auto clocks = [](std::vector<std::uint32_t> code, ArmCode written = ArmCode::Arm) {
        std::vector<std::uint8_t> page;
        const auto put = [&page](std::uint32_t v) {
            page.push_back(static_cast<std::uint8_t>(v));
            page.push_back(static_cast<std::uint8_t>(v >> 8));
        };
        const std::size_t size = written == ArmCode::Thumb16 ? 2 : 4;
        const std::size_t round = code.size() * size;
        while (page.size() < 0x1000) {
            for (std::uint32_t c : code) {
                put(written == ArmCode::Thumb32 ? c >> 16 : c);
                if (size == 4)
                    put(written == ArmCode::Thumb32 ? c : c >> 16);
            }
        }
        page.resize(0x1000);
        unsigned parts = 0;
        for (std::size_t i = 0; i < code.size(); i++) {
            parts += arm_work({code[i], written, static_cast<std::uint32_t>(0x8000 + 0x800 / round * round + i * size),
                               false, page.data()});
        }
        return parts / 8.0 / static_cast<double>(code.size());
    };
    const auto near = [](double here, double kit, double within) {
        return here > kit * (1 - within) && here < kit * (1 + within);
    };
    CHECK(near(clocks({0xE282'2001, 0xE283'3001, 0xE287'7001, 0xE288'8001}), 0.50,
               0.1));                                                 // add r2, r2, #1 and so on: two at once
    CHECK(near(clocks({0xE082'2003}), 0.99, 0.05));                   // add r2, r2, r3: each waits for the last
    CHECK(near(clocks({0x18D2}, ArmCode::Thumb16), 0.99, 0.05));      // the same in Thumb
    CHECK(near(clocks({0xE1A0'2312}), 1.97, 0.05));                   // lsl r2, r2, r3
    CHECK(near(clocks({0xE002'0392}), 3.88, 0.1));                    // mul r2, r2, r3
    CHECK(near(clocks({0xE002'0695, 0xE003'0695}), 1.94, 0.1));       // mul r2, r5, r6; mul r3, r5, r6
    CHECK(near(clocks({0xE594'2004, 0xE594'3008}), 0.98, 0.05));      // ldr r2, [r4, #4]; ldr r3, [r4, #8]
    CHECK(near(clocks({0xE599'9000}), 3.88, 0.1));                    // ldr r9, [r9]
    CHECK(near(clocks({0xE584'2004, 0xE584'3008}), 0.98, 0.05));      // str, str
    CHECK(near(clocks({0xE894'006C}), 1.92, 0.1));                    // ldm r4, {r2, r3, r5, r6}
    CHECK(near(clocks({0xEE30'0A20}), 4.85, 0.1));                    // vadd.f32 s0, s0, s1
    CHECK(near(clocks({0xEE80'0A20}), 14.77, 0.1));                   // vdiv.f32 s0, s0, s1
    CHECK(near(clocks({0xF240'8DE2, 0xF240'ADE2}), 1.94, 0.1));       // vadd.f32 q12, q8, q9; vadd.f32 q13, q8, q9
    CHECK(near(clocks({0xF3BF'8F5F}, ArmCode::Thumb32), 8.34, 0.1));  // dmb sy
    CHECK(near(clocks({0xE594'0000, 0xE594'4004, 0xE081'1000, 0xE354'0000, 0x1AFF'FFFA}), 0.84,
               0.3));  // a loop that adds up a list
    // What is shifted or extended first is needed earlier, and an address later still.
    CHECK(near(clocks({0xE6EF'2072}), 1.97, 0.05));                           // uxtb r2, r2
    CHECK(near(clocks({0xE083'2102}), 2.00, 0.05));                           // add r2, r3, r2, lsl #2
    CHECK(near(clocks({0xE082'3592}), 4.90, 0.05));                           // umull r3, r2, r2, r5
    CHECK(near(clocks({0xE162'0582}), 3.00, 0.05));                           // smulbb r2, r2, r5
    CHECK(near(clocks({0xE285'5000, 0xE790'6005, 0xE085'5006}), 1.67, 0.1));  // add r5, #0; ldr r6, [r0, r5]; add
    CHECK(near(clocks({0xE6EF'5075, 0xE790'6005, 0xE085'5006}), 2.33, 0.1));  // the same with uxtb r5, r5
    CHECK(near(clocks({0x0285'5001, 0x0286'6001}), 1.02, 0.05));              // addeq, addeq: never two at once
    CHECK(near(clocks({0xE107'5055}), 2.00, 0.05));                           // qadd r5, r5, r7
    // What was just stored is loaded again only when it is in the cache.
    CHECK(near(clocks({0xE580'3004, 0xE590'3004}), 3.00, 0.2));  // str r3, [r0, #4]; ldr r3, [r0, #4]
    CHECK(near(clocks({0xE580'3004, 0xE590'3008}), 1.00, 0.1));  // and what is beside it at once
    // One instruction a clock sets the flags, but for the short ones of Thumb.
    CHECK(near(clocks({0xE153'0004, 0xE155'0006}), 1.03, 0.05));          // cmp r3, r4; cmp r5, r6
    CHECK(near(clocks({0x3501, 0x3601}, ArmCode::Thumb16), 0.50, 0.05));  // adds r5, #1; adds r6, #1
    CHECK(near(clocks({0x3501, 0x3601, 0x3701, 0x3901, 0xD1FA}, ArmCode::Thumb16), 0.50,
               0.15));  // a small loop, which the code is there for at once: three of them; subs r1, #1; bne
    // Without the code around it, at the end of a page, and with bytes that are no code, it still has an answer.
    const std::vector<std::uint8_t> ones(0x1000, 0xFF);
    CHECK(arm_work({0xE082'2003, ArmCode::Arm, 0x8000, false, nullptr}) >= 1);
    for (std::uint32_t at = 0xFF0; at < 0x1000; at += 2) {
        CHECK(arm_work({0x18D2, ArmCode::Thumb16, 0x8000 + at, false, ones.data()}) >= 1 &&
              arm_work({0xF000'F800, ArmCode::Thumb32, 0x8000 + at, true, ones.data()}) >= 1);
    }
    // What the caches miss is more in the kernel than elsewhere.
    const ArmInstruction user{0xE082'2003, ArmCode::Arm, 0x8000, false, ones.data()};
    const ArmInstruction kernel{0xE082'2003, ArmCode::Arm, 0x8000, true, ones.data()};
    CHECK(arm_work(user) == arm_work(kernel) && arm_cost(user) > arm_work(user) && arm_cost(kernel) > arm_cost(user) &&
          arm_cost(kernel) < 4096);
}

TEST(arm_costs) {
    const ArmCost cost = [](const ArmInstruction& at) -> unsigned {
        const auto [code, written, address, privileged, page, waits] = at;
        CHECK(!waits);
        // The page is the one that the instruction is in.
        const std::uint8_t* here = page + address % 0x1000;
        CHECK((written == ArmCode::Arm ? here[0] | here[1] << 8 | here[2] << 16 | std::uint32_t{here[3]} << 24
               : written == ArmCode::Thumb16
                   ? here[0] | std::uint32_t{here[1]} << 8
                   : here[2] | here[3] << 8 | here[0] << 16 | std::uint32_t{here[1]} << 24) == code);
        if (written == ArmCode::Thumb16)
            return code == 0x3001 ? 5 : 9;  // adds r0, #1
        if (written == ArmCode::Thumb32)
            return code == 0xF8C1'0010u ? 21 : 13;  // str.w r0, [r1, #0x10]
        const unsigned more = privileged ? 0 : 1;
        switch (code >> 24 & 0xF) {
        case 2: return 4 + more;     // add, sub, movs
        case 0xA: return 11 + more;  // b
        case 0xF: return 100;        // svc
        default: return 30 + more;
        }
    };
    // Half a clock, half a clock, 11 eighths: 19 eighths a round.
    Rig rig;
    rig.load(0, {add_imm(0, 0, 1), add_imm(2, 2, 1), b(8, 0)});
    rig.core.set_cost(cost, 0);
    CHECK(rig.core.run(1).cycles == 2 && rig.core.clocks() == 1);
    CHECK(rig.core.run(1).cycles == 1 && rig.core.clocks() == 2 && rig.core.pc() == 0);  // 19: the branch takes more
    CHECK(rig.core.run(1).cycles == 2 && rig.core.clocks() == 3);                        // 27
    CHECK(rig.core.run(100).cycles == 126 && rig.core.clocks() == 103);  // 43 rounds and 2 are 825, 103 clocks
    CHECK(rig.core.instructions() == 131 && rig.core.reg(0) == 44 && rig.core.reg(2) == 44);
    CHECK(rig.core.run_to_branch(1, 100).cycles == 1 && rig.core.pc() == 0 && rig.core.clocks() == 104);  // 836
    CHECK(rig.core.run_to_branch(2, 3).cycles == 3 && rig.core.pc() == 0 && rig.core.clocks() == 106);    // 855
    CHECK(rig.core.run_to_branch(1, 1).cycles == 1 && rig.core.pc() == 4 && rig.core.clocks() == 107);    // 859
    CHECK(rig.core.run_to_branch(1, 1).cycles == 2 && rig.core.pc() == 0 && rig.core.clocks() == 109);    // 874
    rig.core.reset();
    rig.core.set_cost(nullptr, 0);
    CHECK(rig.core.run(6).cycles == 6 && rig.core.clocks() == 115 && rig.core.instructions() == 138 + 6);

    // Exceptions, an abort and a device in the middle of a stretch, in both instruction sets.
    const auto seen = [&](std::uint64_t (*length)(std::uint32_t& state), std::uint32_t state) {
        Rig r;
        r.load(0, {b(0, 0x100), b(4, 4), 0xE1B0'F00Eu /* svc: movs pc, lr */, b(0xC, 0xC),
                   0xE25E'F004u /* data abort: subs pc, lr, #4 */});
        r.load(0x100,
               {add_imm(0, 0, 1), 0xE5D1'4021u /* ldrb r4, [r1, #0x21] */, add_imm(2, 2, 1), 0xEF00'0000u,
                add_imm(2, 2, 1), 0xE581'2010u /* str r2, [r1, #0x10] */, add_imm(3, 3, 1),
                0xE28F'C001u /* add r12, pc, #1 */, 0xE12F'FF1Cu /* bx r12 */,
                0xF8C1'3001u /* adds r0, #1; str.w r0, [r1, #0x10] */, 0x3001'0010u /* adds */,
                0x3001'DF00u /* svc; adds */, 0x46C0'3001u /* adds; nop */, 0x46C0'4778u /* bx pc; nop */,
                add_imm(3, 3, 1), 0xE195'6F9Fu /* ldrex r6, [r5], not aligned */, add_imm(3, 3, 1), b(0x144, 0x100)});
        r.core.set_reg(1, kDevice);
        r.core.set_reg(5, 0x202);
        r.core.set_cost(cost, 7);
        std::vector<std::uint64_t> when;
        r.dev->on_write = r.dev->on_read = [&] {
            when.push_back(r.core.instructions());
            when.push_back(r.core.clocks());
            when.push_back(r.core.reg(0));
        };
        while (r.core.clocks() < 20'000 && !r.diag.stopped())
            r.core.run(length(state));
        CHECK(!r.diag.stopped() && when.size() > 1000);
        when.resize(900);
        return when;
    };
    const std::vector<std::uint64_t> whole = seen([](std::uint32_t&) -> std::uint64_t { return 100'000; }, 0);
    CHECK(seen([](std::uint32_t&) -> std::uint64_t { return 1; }, 0) == whole);
    for (std::uint32_t seed = 1; seed < 20; seed++) {
        CHECK(seen([](std::uint32_t& s) -> std::uint64_t { return (s = s * 1'103'515'245 + 12'345) >> 16 & 63; },
                   seed) == whole);
    }
    CHECK(whole[0] == 2 && whole[1] == (11 + 4) / 8 &&
          whole[2] == 1);  // b, add; and then the read, which takes 7 clocks more
    CHECK(whole[3] == 7 && whole[4] == (15 + 30 + 56 + 4 + 100 + 30 + 4) / 8);              // add, svc, movs, add
    CHECK(whole[6] == 12 && whole[7] == (239 + 30 + 4 + 4 + 30 + 5) / 8 && whole[8] == 2);  // str, two adds, bx, adds
    const std::uint64_t thumb = 5 + 21 + 5 + 9 + 30 + 5 + 5 + 9 + 9;
    const std::uint64_t last = 4 + 30 + 4 + 4 + 11;
    CHECK(whole[9] == 2 + 24 && whole[10] == (239 + 30 + 4 + 4 + 30 + thumb + last + 4) / 8);  // a round later
}

TEST(arm_runs_counted) {
    Rig rig;
    rig.load(0, {
                    add_imm(0, 0, 1),  // 0: add r0, r0, #1
                    b(4, 0),           // 4: b 0
                });
    CHECK(rig.core.index() == 0 && rig.core.pc() == 0 && rig.core.instructions() == 0);

    RunResult r = rig.core.run(0);
    CHECK(r.cycles == 0 && r.reason == StopReason::Budget && rig.core.reg(0) == 0);

    r = rig.core.run(1000);
    CHECK(r.cycles == 1000 && r.reason == StopReason::Budget);
    CHECK(rig.core.reg(0) == 500 && rig.core.pc() == 0);

    r = rig.core.run(1);
    CHECK(r.cycles == 1 && r.reason == StopReason::Budget);
    CHECK(rig.core.reg(0) == 501 && rig.core.pc() == 4 && rig.core.reg(15) == 4);
    CHECK(rig.core.instructions() == 1001);
    CHECK(!rig.diag.stopped());

    // Registers can be set from outside, the program counter among them.
    rig.core.set_reg(0, 7);
    rig.core.set_reg(15, 0);
    r = rig.core.run(1);
    CHECK(r.cycles == 1 && rig.core.reg(0) == 8 && rig.core.pc() == 4);

    // Reset: back at the vector in supervisor mode, ARM state, interrupts masked. The
    // count is since construction, and the core still sees its RAM.
    rig.core.reset();
    CHECK(rig.core.pc() == 0);
    CHECK((rig.core.cpsr() & 0x1F) == 0x13 && (rig.core.cpsr() & 0x20) == 0 && (rig.core.cpsr() & 0xC0) == 0xC0);
    CHECK(rig.core.instructions() == 1002);
    r = rig.core.run(3);
    CHECK(r.cycles == 3 && r.reason == StopReason::Budget && rig.core.pc() == 4);
    CHECK(rig.core.instructions() == 1005);

    // wfi ends the run early: the core is asleep, and stays so with no interrupt.
    const std::initializer_list<std::uint32_t> napper = {
        add_imm(0, 0, 1),  // 0: add r0, r0, #1
        kWfi,              // 4: wfi
        add_imm(0, 0, 1),  // 8: add r0, r0, #1   (only once woken)
        b(0xC, 0xC),       // C: b .
    };
    Rig idle;
    idle.load(0, napper);
    r = idle.core.run(100);
    CHECK(r.cycles == 2 && r.reason == StopReason::Sleep && idle.core.reg(0) == 1);
    r = idle.core.run(100);
    CHECK(r.cycles == 0 && r.reason == StopReason::Sleep && idle.core.reg(0) == 1 && idle.core.pc() == 8);
    CHECK(idle.core.instructions() == 2);
    // A line wakes it, masked or not (it is masked here: the program goes on).
    idle.core.set_irq(0, true);
    r = idle.core.run(1);
    CHECK(r.cycles == 1 && r.reason == StopReason::Budget && idle.core.reg(0) == 2 && idle.core.pc() == 0xC);
    idle.core.set_irq(0, false);
    CHECK(throws<std::logic_error>([&] { idle.core.set_irq(2, true); }));
    CHECK(!idle.diag.stopped());

    // The same when the wfi is the last instruction the run was allowed, and when the
    // program is stepped one instruction at a time.
    Rig exact;
    exact.load(0, napper);
    r = exact.core.run(2);
    CHECK(r.cycles == 2 && r.reason == StopReason::Sleep);
    r = exact.core.run(5);
    CHECK(r.cycles == 0 && r.reason == StopReason::Sleep && exact.core.reg(0) == 1);
    Rig stepped;
    stepped.load(0, napper);
    r = stepped.core.run(1);
    CHECK(r.cycles == 1 && r.reason == StopReason::Budget);
    r = stepped.core.run(1);
    CHECK(r.cycles == 1 && r.reason == StopReason::Sleep);
    r = stepped.core.run(1);
    CHECK(r.cycles == 0 && r.reason == StopReason::Sleep && stepped.core.reg(0) == 1 &&
          stepped.core.instructions() == 2);
}

// Thumb state: a run can end inside an IT block, and the next goes on in it.
TEST(arm_thumb_it_block_counts) {
    const std::initializer_list<std::uint32_t> program = {
        thumb(0x2000,   // 100: movs r0, #0
              0x2800),  // 102: cmp r0, #0
        thumb(0xBF04,   // 104: itt eq
              0x3101),  // 106: addeq r1, #1
        thumb(0x3101,   // 108: addeq r1, #1
              0x3201),  // 10A: adds r2, #1
        thumb(0xE7F9,   // 10C: b 0x102
              0xBF00),  // 10E: nop   (never reached)
    };
    Rig rig;
    rig.load(0x100, program);
    rig.core.set_reg(15, 0x101);  // bit 0: Thumb
    RunResult r = rig.core.run(2);
    CHECK(r.cycles == 2 && r.reason == StopReason::Budget);
    CHECK(rig.core.pc() == 0x104 && (rig.core.cpsr() & 0x20) && rig.core.reg(1) == 0);
    r = rig.core.run(1);  // the it
    CHECK(r.cycles == 1 && r.reason == StopReason::Budget && rig.core.pc() == 0x106 && rig.core.reg(1) == 0);
    r = rig.core.run(1);
    CHECK(r.cycles == 1 && r.reason == StopReason::Budget && rig.core.pc() == 0x108 && rig.core.reg(1) == 1);
    r = rig.core.run(1);
    CHECK(r.cycles == 1 && r.reason == StopReason::Budget);
    CHECK(rig.core.pc() == 0x10A && rig.core.reg(1) == 2 && rig.core.instructions() == 5);
    r = rig.core.run(2);
    CHECK(r.cycles == 2 && r.reason == StopReason::Budget);
    CHECK(rig.core.pc() == 0x102 && rig.core.reg(2) == 1 && (rig.core.cpsr() & 0x20));

    // Stepped, the program does what it does in one run of the same length.
    for (int i = 0; i < 40; i++)
        CHECK(rig.core.run(1).reason == StopReason::Budget);
    Rig whole;
    whole.load(0x100, program);
    whole.core.set_reg(15, 0x101);
    r = whole.core.run(rig.core.instructions());
    CHECK(r.cycles == rig.core.instructions() && r.reason == StopReason::Budget);
    CHECK(whole.core.pc() == rig.core.pc() && whole.core.reg(1) == rig.core.reg(1) &&
          whole.core.reg(2) == rig.core.reg(2) && whole.core.reg(2) > 5);
}

// A run of whole stretches stops before a stretch that has more instructions than are left,
// but does at least one; the rest of the count is done by the next run.
// A turn that may go on ends behind the first branch after its count, wherever the translator has
// cut the code: it does so in front of what it has seen reach a device, and between two pages.
TEST(arm_turns_end_at_branches) {
    const auto turns = [](std::uint64_t count, std::uint64_t most, const std::function<void(Rig&)>& before) {
        Rig rig;
        // From 0xFF0 over the end of the page: a device in the middle, an abort, and back.
        rig.load(0x10, {kSubsPcLr4});
        rig.load(0xFF0, {add_imm(0, 0, 1), str(0, 1, 0x10), add_imm(2, 2, 1), add_imm(3, 3, 1), add_imm(3, 3, 1),
                         0xE1954F9F, add_imm(3, 3, 1),  // ldrex r4, [r5]
                         b(0x100C, 0x1010), add_imm(6, 6, 1), str(0, 1, 0x10), str(0, 1, 0x10), add_imm(6, 6, 1),
                         b(0x1020, 0xFF0)});
        rig.core.set_reg(1, 0xE0000000);
        rig.core.set_reg(5, 0x2001);  // not aligned, which an ldrex minds
        rig.core.set_reg(15, 0xFF0);
        before(rig);
        rig.core.set_reg(15, 0xFF0);
        std::vector<std::pair<std::uint64_t, std::uint32_t>> ends;
        for (int n = 0; n < 40; n++) {
            const RunResult r = rig.core.run_to_branch(count, most);
            CHECK(r.reason == StopReason::Budget);
            ends.emplace_back(r.cycles, rig.core.pc());
        }
        return ends;
    };
    const auto nothing = [](Rig&) {};
    // The two branches, the abort and the return from it.
    const auto branched = [](std::uint32_t pc) { return pc == 0xFF0 || pc == 0x1010 || pc == 0x10 || pc == 0x1008; };
    // One instruction at a time, no device shares a block with what is before it: nothing is learned.
    const auto step = [](Rig& rig) {
        for (int n = 0; n < 26; n++)
            rig.core.run(1);
    };
    const auto fresh = [](Rig& rig) { rig.core.set_fresh(true); };
    // An abort in the middle of a block that had been given more than the count: that is the end.
    CHECK((turns(4, 1000, nothing)[0] == std::pair<std::uint64_t, std::uint32_t>{6, 0x10}));
    for (std::uint64_t count = 1; count < 30; count++) {
        const auto ends = turns(count, 1000, nothing);
        for (const auto& [ran, pc] : ends)
            CHECK(ran >= count && ran < count + 14 && branched(pc));
        CHECK(turns(count, 1000, step) == ends && turns(count, 1000, fresh) == ends);
        for (const auto& [ran, pc] : turns(count, count + 2, step))  // the most there may be is exact
            CHECK(ran == count + 2 || (ran >= count && ran < count + 2 && branched(pc)));
    }
}

// Whatever the lengths of the runs, the same happens after the same number of
// instructions: accesses to a device in the middle of straight code and inside an IT
// block, an interrupt that one of them raises, aborts, undefined instructions and svc.
TEST(arm_counts_at_any_length) {
    const auto what = [](std::uint64_t length) {
        Rig rig;
        rig.load(0, {b(0, 0x100), kMovsPcLr, kMovsPcLr, b(0xC, 0xC), kSubsPcLr4, b(0x14, 0x14), b(0x18, 0x80)});
        rig.load(0x80, {mov_imm(9, 0x99), str(9, 1, 0x10), kSubsPcLr4});  // the interrupt: tells the device
        rig.load(0x100, {
                            movw(1, 0),
                            movt(1, 0xE000),  // the device
                            movw(5, 0x2001),
                            movw(7, 0x201),
                            mrc(15, 0, 0, 1, 0, 0),
                            orr_imm(0, 0, 2),
                            mcr(15, 0, 0, 1, 0, 0),  // SCTLR.A
                            kCpsieI,
                            add_imm(2, 2, 1),  // 120
                            str(2, 1, 0x10),   // 124: a device
                            add_imm(3, 3, 1),  // 128
                            ldr(4, 5, 0),      // 12C: not aligned: a data abort
                            add_imm(3, 3, 1),  // 130
                            kUdf,              // 134
                            ldrb(6, 1, 0x21),  // 138: a device
                            kSvc,              // 13C
                            0xE12FFF37,        // 140: blx r7
                            add_imm(3, 3, 1),  // 144
                            b(0x148, 0x120),   // 148
                        });
        rig.load(0x200, {
                            thumb(0x4292, 0xBF0C),  // 200: cmp r2, r2; ite eq
                            thumb(0x610A, 0x3301),  // 204: streq r2, [r1, #0x10]; addne r3, #1
                            thumb(0x4770, 0xBF00),  // 208: bx lr
                        });
        std::vector<std::string> events;
        const auto note = [&](const std::string& event) {
            events.push_back(std::to_string(rig.core.instructions()) + " " + event);
        };
        rig.core.on_trace = note;
        rig.dev->on_write = [&] {
            const std::uint32_t value = rig.dev->calls.back().value;
            note("device " + std::to_string(value) + " from " + std::to_string(rig.diag.pc()));
            if (value == 0x99) {
                rig.core.set_irq(0, false);
            } else if (value % 3 == 0) {
                rig.core.set_irq(0, true);
            }
        };
        for (std::uint64_t left = 900; left;) {
            const RunResult r = rig.core.run(std::min(length, left));
            CHECK(r.reason == StopReason::Budget && r.cycles == std::min(length, left));
            left -= r.cycles;
        }
        for (unsigned n = 0; n < 16; n++)
            note(std::to_string(rig.core.reg(n)));
        return events;
    };
    const std::vector<std::string> whole = what(900);
    CHECK(whole.size() > 200);
    for (const std::uint64_t length : {1, 2, 3, 5, 8, 13, 64, 257}) {
        if (what(length) != whole)
            throw TestFailure("not the same in runs of " + std::to_string(length));
    }
}

// Code that has only met RAM reaches a device, in a chain after an access to one and in a run
// that ends with it: the device sees the right count.
TEST(arm_ram_then_device) {
    const auto what = [](std::uint64_t before, std::uint64_t after) {
        Rig rig;
        rig.load(0, {str(2, 1, 0x10), add_imm(2, 2, 1), b(8, 0x10), kUdf, add_imm(2, 2, 1), str(2, 3, 0),
                     add_imm(2, 2, 1), b(0x1C, 0)});
        std::vector<std::uint64_t> seen;
        rig.dev->on_write = [&] { seen.push_back(rig.core.instructions()); };
        rig.core.set_reg(1, kDevice);
        rig.core.set_reg(3, 0x8000);
        for (std::uint64_t left = 70; left; left -= std::min(before, left))  // seven to a round
            CHECK(rig.core.run(std::min(before, left)).cycles == std::min(before, left));
        rig.core.set_reg(3, kDevice + 0x10);
        for (std::uint64_t left = 35; left; left -= std::min(after, left))
            CHECK(rig.core.run(std::min(after, left)).cycles == std::min(after, left));
        CHECK(!rig.diag.stopped());
        return seen;
    };
    const std::vector<std::uint64_t> whole = what(1, 1);
    CHECK(whole.size() == 20);
    for (const std::uint64_t length : {2, 3, 5, 7, 70})
        CHECK(what(length, length) == whole && what(70, length) == whole && what(length, 35) == whole);
}

// Runs that end inside a long block, each at another place: the table of shorter forms has one
// place for several of them (180 and 5 at address 0 among others), and must not mix them up.
TEST(arm_shorter_forms_apart) {
    Rig rig;
    for (std::uint32_t at = 0; at < 0x400; at += 4)
        rig.load(at, {add_imm(0, 0, 1)});
    rig.load(0x400, {b(0x400, 0x400)});
    for (unsigned round = 0; round < 3; round++) {
        for (const std::uint32_t count : {180, 5, 1, 176, 180, 9, 184}) {
            rig.core.set_reg(0, 0);
            rig.core.set_reg(15, 0);
            CHECK(rig.core.run(count).cycles == count && rig.core.reg(0) == count && rig.core.pc() == 4 * count);
        }
    }
}

// More instructions than 16 bits count, in one chain of blocks that nothing interrupts.
TEST(arm_long_chains) {
    Rig rig;
    rig.load(0, {add_imm(0, 0, 1), add_imm(1, 1, 1), b(8, 0x10), kUdf, add_imm(2, 2, 1), b(0x14, 0)});
    RunResult r = rig.core.run(500'004);  // five to a round
    CHECK(r.cycles == 500'004 && r.reason == StopReason::Budget && rig.core.instructions() == 500'004);
    CHECK(rig.core.reg(0) == 100'001 && rig.core.reg(1) == 100'001 && rig.core.reg(2) == 100'001 &&
          rig.core.pc() == 0x14);
    // One that may go on ends with a branch, and does not do more than it may.
    r = rig.core.run_to_branch(70'000, 200'000);  // from 14: the branch, 13999 rounds and 4, and the branch
    CHECK(r.cycles == 70'001 && rig.core.pc() == 0);
    r = rig.core.run_to_branch(1, 200'000);
    CHECK(r.cycles == 3 && rig.core.pc() == 0x10);
    r = rig.core.run_to_branch(69'997, 200'000);  // 2 and 13999 rounds: it is at a branch already
    CHECK(r.cycles == 69'997 && rig.core.pc() == 0);
    r = rig.core.run_to_branch(69'996, 69'997);  // 13999 rounds and 1; one more, which is no branch
    CHECK(r.cycles == 69'997 && rig.core.pc() == 8 && !rig.diag.stopped());
}

// A Thumb block that ends inside an IT block (a conditional return) and goes on in ARM
// state: the ARM code that follows is counted and stopped as exactly as any other.
TEST(arm_it_block_return_to_arm) {
    Rig rig;
    rig.load(0x100, {
                        thumb(0x4280,   // 100: cmp r0, r0
                              0xBF08),  // 102: it eq
                        thumb(0x4708,   // 104: bxeq r1
                              0xBF00),  // 106: nop   (never reached)
                    });
    rig.load(0x200, {
                        add_imm(0, 0, 1),  // 200: add r0, r0, #1
                        b(0x204, 0x200),   // 204: b 0x200
                    });
    rig.core.set_reg(1, 0x200);   // an ARM-state address
    rig.core.set_reg(15, 0x101);  // bit 0: Thumb
    RunResult r = rig.core.run(4);
    CHECK(r.cycles == 4 && r.reason == StopReason::Budget);
    CHECK(rig.core.pc() == 0x204 && rig.core.reg(0) == 1 && (rig.core.cpsr() & 0x20) == 0);
    for (std::uint32_t step = 0; step < 10; step++) {
        r = rig.core.run(1);
        CHECK(r.cycles == 1 && r.reason == StopReason::Budget);
        CHECK(rig.core.pc() == (step % 2 ? 0x204u : 0x200u) && rig.core.reg(0) == 1 + (step + 1) / 2);
    }
    CHECK(rig.core.instructions() == 14 && !rig.diag.stopped());

    // A branch to itself is the same instruction each time, and each one counts.
    Rig spin;
    spin.load(0x100, {
                         thumb(0x4280,   // 100: cmp r0, r0
                               0xBF08),  // 102: it eq
                         thumb(0x4708,   // 104: bxeq r1
                               0xBF00),  // 106: nop   (never reached)
                     });
    spin.load(0x200, {b(0x200, 0x200)});  // 200: b .
    spin.core.set_reg(1, 0x200);
    spin.core.set_reg(15, 0x101);
    r = spin.core.run(5);
    CHECK(r.cycles == 5 && r.reason == StopReason::Budget && spin.core.pc() == 0x200);
    r = spin.core.run(3);
    CHECK(r.cycles == 3 && r.reason == StopReason::Budget && spin.core.instructions() == 8);
}

TEST(arm_shares_ram) {
    Rig rig;
    rig.load(0, {
                    movw(1, 0x8000),  // 00: movw r1, #0x8000
                    movw(0, 0x5678),  // 04: movw r0, #0x5678
                    movt(0, 0x1234),  // 08: movt r0, #0x1234
                    str(0, 1, 0),     // 0C: str r0, [r1]
                    ldr(2, 1, 4),     // 10: ldr r2, [r1, #4]
                    b(0x14, 0x14),    // 14: b .
                });
    RunResult r = rig.core.run(4);
    CHECK(r.cycles == 4 && r.reason == StopReason::Budget);
    // What the core stored is in the Ram the bus maps.
    const ByteSpan bytes = rig.ram->bytes();
    CHECK(bytes[0x8000] == 0x78 && bytes[0x8001] == 0x56 && bytes[0x8002] == 0x34 && bytes[0x8003] == 0x12);
    CHECK(rig.mem32(0x8000) == 0x12345678);
    // What the host writes through the bus is what the core then loads.
    CHECK(rig.bus.write(0x8004, 4, 0xCAFEF00D));
    r = rig.core.run(1);
    CHECK(r.cycles == 1 && rig.core.reg(2) == 0xCAFEF00D);
    CHECK(rig.recorder.seen.empty());  // RAM is not a device: nothing was observed
    CHECK(!rig.diag.stopped());
}

TEST(arm_bus_device_access) {
    Rig rig;
    rig.load(0, {
                    movw(2, 0x0000),   // 00: movw r2, #0
                    movt(2, 0xE000),   // 04: movt r2, #0xE000
                    movw(0, 0xBEEF),   // 08: movw r0, #0xBEEF
                    movt(0, 0xDEAD),   // 0C: movt r0, #0xDEAD
                    str(0, 2, 0x10),   // 10: str r0, [r2, #0x10]
                    ldrb(3, 2, 0x21),  // 14: ldrb r3, [r2, #0x21]
                    b(0x18, 0x18),     // 18: b .
                });
    const RunResult r = rig.core.run(8);
    CHECK(r.cycles == 8 && r.reason == StopReason::Budget);
    CHECK(!rig.diag.stopped());
    CHECK(rig.core.reg(3) == 0x5A);
    // The device saw one 4-byte write and one 1-byte read, at its own offsets.
    CHECK(rig.dev->calls.size() == 2);
    CHECK((rig.dev->calls[0] == Call{0, 0x10, 4, true, 0xDEADBEEF}));
    CHECK((rig.dev->calls[1] == Call{0, 0x21, 1, false, 0x5A}));
    // The observer saw each with the address of the instruction that made it.
    CHECK(rig.recorder.seen.size() == 2);
    CHECK((rig.recorder.seen[0] == Call{0x10, kDevice + 0x10, 4, true, 0xDEADBEEF}));
    CHECK((rig.recorder.seen[1] == Call{0x14, kDevice + 0x21, 1, false, 0x5A}));

    {
        // A device that stops the run itself: the core stays on that instruction.
        Rig stop;
        stop.load(0, {
                         movw(2, 0x0000),   // 00: movw r2, #0
                         movt(2, 0xE000),   // 04: movt r2, #0xE000
                         str(0, 2, 0x34),   // 08: str r0, [r2, #0x34]
                         add_imm(5, 5, 1),  // 0C: add r5, r5, #1   (must not run)
                         b(0x10, 0x10),     // 10: b .
                     });
        const RunResult s = stop.core.run(100);
        CHECK(s.reason == StopReason::Fault && s.cycles == 2);
        CHECK(stop.diag.report().kind == "guest failure" && stop.diag.report().pc == 8);
        CHECK(stop.core.reg(5) == 0 && stop.core.pc() == 8 && stop.core.instructions() == 2);
    }
    {
        // An exception out of a device comes out of run(), not through the translator.
        Rig bug;
        bug.load(0, {
                        movw(2, 0x0000),   // 00: movw r2, #0
                        movt(2, 0xE000),   // 04: movt r2, #0xE000
                        str(0, 2, 0x30),   // 08: str r0, [r2, #0x30]
                        add_imm(5, 5, 1),  // 0C: add r5, r5, #1   (must not run)
                        b(0x10, 0x10),     // 10: b .
                    });
        CHECK(throws<std::runtime_error>([&] { bug.core.run(100); }));
        CHECK(bug.core.reg(5) == 0 && bug.core.pc() == 8 && bug.core.instructions() == 2);
        // It has come out once: the next run is one like any other.
        bug.core.set_reg(15, 0xC);
        CHECK(bug.core.run(3).cycles == 3 && bug.core.reg(5) == 1 && bug.core.pc() == 0x10);
    }
}

// A device can end the run of the core that is accessing it: after that instruction,
// which is done and counted, or after the IT block it is in.
TEST(arm_end_run) {
    {
        Rig rig;
        rig.load(0, {
                        movw(2, 0x0000),   // 00: movw r2, #0
                        movt(2, 0xE000),   // 04: movt r2, #0xE000
                        str(0, 2, 0x10),   // 08: str r0, [r2, #0x10]
                        add_imm(5, 5, 1),  // 0C: add r5, r5, #1
                        b(0x10, 0x10),     // 10: b .
                    });
        rig.dev->on_write = [&] { rig.core.end_run(); };
        RunResult r = rig.core.run(100);
        CHECK(r.cycles == 3 && r.reason == StopReason::Budget && !rig.diag.stopped());
        CHECK(rig.dev->calls.size() == 1 && rig.core.pc() == 0xC && rig.core.reg(5) == 0);
        r = rig.core.run(4);  // it was for that run only
        CHECK(r.cycles == 4 && r.reason == StopReason::Budget && rig.core.reg(5) == 1);
        CHECK(rig.dev->calls.size() == 1 && rig.core.instructions() == 7);
        CHECK(throws<std::logic_error>([&] { rig.core.end_run(); }));
    }
    {
        Rig rig;
        rig.load(0x100, {
                            thumb(0x4280,   // 100: cmp r0, r0
                                  0xBF04),  // 102: itt eq
                            thumb(0x6110,   // 104: streq r0, [r2, #0x10]
                                  0x3101),  // 106: addeq r1, #1
                            thumb(0x3301,   // 108: adds r3, #1
                                  0xE7FE),  // 10A: b .
                        });
        rig.core.set_reg(2, kDevice);
        rig.core.set_reg(15, 0x101);
        rig.dev->on_write = [&] { rig.core.end_run(); };
        const RunResult r = rig.core.run(100);
        CHECK(r.cycles == 3 && r.reason == StopReason::Budget && rig.dev->calls.size() == 1);
        CHECK(rig.core.pc() == 0x106 && rig.core.reg(1) == 0 && rig.core.reg(3) == 0);
    }
}

// Somebody may take care of what the bus does not answer: the core goes on with what a read is said to have given.
TEST(arm_unanswered_told) {
    Rig rig;
    struct Told {
        bool write;
        unsigned size;
        Addr at;
        std::uint32_t value;
        bool operator==(const Told&) const = default;
    };
    std::vector<Told> told;
    rig.core.on_unanswered = [&](const BusFault& f, std::uint32_t& value) {
        const bool write = f.access == Access::Write;
        told.push_back({write, f.size, f.addr, write ? value : 0});
        value = 0x1234'5678;
        return f.addr != 0x4000'0010;
    };
    rig.load(0, {
                    movw(1, 0x0000),   // 00: movw r1, #0
                    movt(1, 0x4000),   // 04: movt r1, #0x4000
                    ldr(0, 1, 4),      // 08: ldr r0, [r1, #4]
                    str(0, 1, 8),      // 0C: str r0, [r1, #8]
                    ldr(2, 1, 0x10),   // 10: ldr r2, [r1, #0x10]
                    add_imm(5, 5, 1),  // 14: add r5, r5, #1   (must not run)
                });
    const RunResult r = rig.core.run(100);
    CHECK((told == std::vector<Told>{
                       {false, 4, 0x4000'0004, 0}, {true, 4, 0x4000'0008, 0x1234'5678}, {false, 4, 0x4000'0010, 0}}));
    CHECK(r.reason == StopReason::Fault && r.cycles == 4 && rig.core.reg(0) == 0x1234'5678 && rig.core.pc() == 0x10 &&
          rig.diag.report().kind == "bus fault");
}

TEST(arm_unmapped_stops) {
    {
        // A load from an address nothing maps.
        Rig rig;
        rig.load(0, {
                        movw(1, 0x0000),   // 00: movw r1, #0
                        movt(1, 0x4000),   // 04: movt r1, #0x4000
                        ldr(0, 1, 4),      // 08: ldr r0, [r1, #4]
                        add_imm(5, 5, 1),  // 0C: add r5, r5, #1   (must not run)
                        b(0x10, 0x10),     // 10: b .
                    });
        RunResult r = rig.core.run(100);
        CHECK(r.reason == StopReason::Fault && r.cycles == 2);  // the instruction that failed is not counted
        CHECK(rig.diag.stopped());
        CHECK(rig.diag.report().kind == "bus fault" && rig.diag.report().pc == 8);
        CHECK(rig.said("40000004") && rig.said("core 0") && rig.said("read") && rig.said("unmapped"));
        CHECK(rig.core.reg(5) == 0 && rig.core.pc() == 8 && rig.core.instructions() == 2);
        // A stopped machine does not run on.
        r = rig.core.run(100);
        CHECK(r.reason == StopReason::Fault && r.cycles == 0 && rig.core.instructions() == 2);
    }
    {
        // A store to an address nothing maps.
        Rig rig;
        rig.load(0, {
                        movw(1, 0x0000),   // 00: movw r1, #0
                        movt(1, 0x4000),   // 04: movt r1, #0x4000
                        str(0, 1, 0),      // 08: str r0, [r1]
                        add_imm(5, 5, 1),  // 0C: add r5, r5, #1   (must not run)
                    });
        const RunResult r = rig.core.run(100);
        CHECK(r.reason == StopReason::Fault && r.cycles == 2);
        CHECK(rig.diag.report().kind == "bus fault" && rig.diag.report().pc == 8);
        CHECK(rig.said("40000000") && rig.said("core 0") && rig.said("write"));
        CHECK(rig.core.reg(5) == 0 && rig.core.pc() == 8);
    }
    {
        // A device offset the device does not model, on another core number.
        Rig rig(3);
        rig.load(0, {
                        movw(2, 0x0000),   // 00: movw r2, #0
                        movt(2, 0xE000),   // 04: movt r2, #0xE000
                        ldr(0, 2, 0x40),   // 08: ldr r0, [r2, #0x40]
                        add_imm(5, 5, 1),  // 0C: add r5, r5, #1   (must not run)
                    });
        const RunResult r = rig.core.run(100);
        CHECK(r.reason == StopReason::Fault && r.cycles == 2);
        CHECK(rig.diag.stopped());
        CHECK(rig.diag.report().kind == "bus fault" && rig.diag.report().pc == 8);
        CHECK(rig.said("e0000040") && rig.said("core 3") && rig.said("test device"));
        CHECK(rig.core.reg(5) == 0 && rig.core.pc() == 8);
        CHECK(rig.dev->calls.empty() && rig.recorder.seen.empty());
    }
    {
        // A load that fails inside a Thumb IT block, where the translator cannot stop at
        // once: the run still ends there, and nothing after the block runs.
        Rig rig;
        rig.load(0x100, {
                            thumb(0x2800,   // 100: cmp r0, #0
                                  0xBF04),  // 102: itt eq
                            thumb(0x6823,   // 104: ldreq r3, [r4]
                                  0x3101),  // 106: addeq r1, #1
                            thumb(0x3201,   // 108: adds r2, #1   (must not run)
                                  0xE7FE),  // 10A: b .
                        });
        rig.core.set_reg(4, 0x40000000);
        rig.core.set_reg(15, 0x101);  // bit 0: Thumb
        RunResult r = rig.core.run(100);
        CHECK(r.reason == StopReason::Fault && r.cycles == 2);
        CHECK(rig.diag.report().kind == "bus fault" && rig.diag.report().pc == 0x104);
        CHECK(rig.said("40000000") && rig.said("core 0") && rig.said("read"));
        CHECK(rig.core.reg(2) == 0 && rig.core.pc() == 0x104 && rig.core.instructions() == 2);
        r = rig.core.run(100);
        CHECK(r.reason == StopReason::Fault && r.cycles == 0 && rig.core.reg(2) == 0);
    }
    {
        // Execution reaching memory nothing maps.
        Rig rig;
        rig.load(0, {
                        movw(1, 0x0000),  // 00: movw r1, #0
                        movt(1, 0x4000),  // 04: movt r1, #0x4000
                        bx(1),            // 08: bx r1
                    });
        const RunResult r = rig.core.run(100);
        CHECK(r.reason == StopReason::Fault && r.cycles == 3);
        CHECK(rig.diag.stopped());
        CHECK(rig.diag.report().kind == "bus fault" && rig.diag.report().pc == 0x40000000);
        CHECK(rig.said("40000000") && rig.said("core 0") && rig.said("fetch"));
        CHECK(rig.core.pc() == 0x40000000);
    }
    {
        // Execution reaching a device is the same stop: devices hold no code.
        Rig rig;
        rig.core.set_reg(15, kDevice + 0x20);
        const RunResult r = rig.core.run(100);
        CHECK(r.reason == StopReason::Fault && r.cycles == 0);
        CHECK(rig.diag.report().kind == "bus fault" && rig.diag.report().pc == kDevice + 0x20);
        CHECK(rig.said("e0000020") && rig.said("fetch") && rig.said("test device"));
        CHECK(rig.dev->calls.empty());
    }
    {
        // RAM must be given to the core in whole pages, before it first runs.
        Rig rig;
        static std::uint8_t page[0x2000];
        CHECK(throws<std::logic_error>([&] { rig.core.map_ram(0x20000800, page, 0x1000); }));
        CHECK(throws<std::logic_error>([&] { rig.core.map_ram(0x20000000, page, 0x800); }));
        CHECK(throws<std::logic_error>([&] { rig.core.map_ram(0x0000F000, page, 0x2000); }));  // overlaps
        rig.load(0, {b(0, 0)});                                                                // 00: b .
        CHECK(rig.core.run(1).cycles == 1);
        CHECK(throws<std::logic_error>([&] { rig.core.map_ram(0x20000000, page, 0x1000); }));
    }
}

// What a cold reset leaves, whatever the core was doing before.
TEST(arm_reset_state) {
    Rig rig;
    rig.load(0, {
                    movw(0, 0x4000),          // 00: movw r0, #0x4000
                    mcr(15, 0, 0, 2, 0, 0),   // 04: mcr p15, 0, r0, c2, c0, 0   (TTBR0)
                    mcr(15, 0, 0, 12, 0, 0),  // 08: mcr p15, 0, r0, c12, c0, 0  (VBAR)
                    kCpsieI,                  // 0C: cpsie i
                    movw(1, 0x101),           // 10: movw r1, #0x101
                    bx(1),                    // 14: bx r1   (to Thumb)
                });
    rig.load(0x100, {thumb(0xE7FE, 0xBF00)});  // 100: b . ; 102: nop
    RunResult r = rig.core.run(8);
    CHECK(r.cycles == 8 && r.reason == StopReason::Budget);
    CHECK(rig.core.pc() == 0x100 && (rig.core.cpsr() & 0xA0) == 0x20);  // Thumb, I clear
    CHECK(rig.cp15(0, 2, 0, 0) == 0x4000 && rig.cp15(0, 12, 0, 0) == 0x4000);

    rig.core.reset();
    CHECK(rig.core.pc() == 0);
    CHECK(rig.mode() == kSvcMode && (rig.core.cpsr() & 0xC0) == 0xC0 && (rig.core.cpsr() & 0x20) == 0);
    CHECK(rig.core.secure() && !rig.core.halted());
    // SCTLR in the secure bank is the Cortex-A9's reset value: the MMU, the caches,
    // branch prediction, high vectors and the access flag are off. The bits that are
    // set are ones the A9 always reads as 1.
    const std::uint32_t sctlr = rig.cp15(0, 1, 0, 0);
    CHECK((sctlr & 0x3000'3805) == 0);  // AFE, TRE, V, I, Z, C, M
    CHECK(sctlr == 0x00C5'0078);
    CHECK((rig.cp15(0, 1, 1, 0) & 1) == 0);  // SCR.NS
    CHECK(rig.cp15(0, 2, 0, 0) == 0 && rig.cp15(0, 12, 0, 0) == 0);
    CHECK(rig.cp15(0, 12, 0, 1) == 0 && rig.cp15(0, 2, 0, 1) == 0 && rig.cp15(0, 2, 0, 2) == 0);  // MVBAR, TTBR1, TTBCR
    CHECK(rig.cp15(0, 3, 0, 0) == 0 && rig.cp15(0, 1, 0, 2) == 0);                                // DACR, CPACR
    // The core still reports what it does after a reset.
    rig.core.set_irq(0, true);
    rig.core.run(5);  // up to cpsie i, then the instruction at the IRQ vector (a zero word: andeq r0, r0, r0)
    CHECK(rig.core.pc() == 0x401C && rig.mode() == kIrq && rig.traced("IRQ"));

    // A core as constructed is in the same state.
    Rig fresh;
    CHECK(fresh.core.pc() == 0 && fresh.mode() == kSvcMode && (fresh.core.cpsr() & 0xE0) == 0xC0);
    CHECK(fresh.core.secure() && !fresh.core.halted() && fresh.cp15(0, 1, 0, 0) == sctlr);
    // Coordinates the model has no register at, or nothing to read at, are the
    // caller's mistake: never a zero.
    CHECK(throws<std::logic_error>([&] { fresh.core.sysreg(15, 0, 15, 15, 7, true); }));
    CHECK(throws<std::logic_error>([&] { fresh.core.sysreg(15, 0, 7, 5, 0, true); }));  // ICIALLU: an operation
    CHECK(throws<std::logic_error>([&] { fresh.core.sysreg(16, 0, 1, 0, 0, true); }));
}

// Exceptions the guest causes go to the guest's own vectors.
TEST(arm_exceptions_to_guest) {
    Rig rig;
    rig.load(0, {
                    movw(0, 0x1000),          // 00: movw r0, #0x1000
                    mcr(15, 0, 0, 12, 0, 0),  // 04: mcr p15, 0, r0, c12, c0, 0  (VBAR = 0x1000)
                    mov_imm(1, 1),            // 08: mov r1, #1
                    kUdf,                     // 0C: udf
                    kSvc,                     // 10: svc #0
                    movw(2, 0x0000),          // 14: movw r2, #0
                    movt(2, 0x4000),          // 18: movt r2, #0x4000
                    ldr(3, 2, 0),             // 1C: ldr r3, [r2]   (nothing is mapped there)
                    b(0x20, 0x20),            // 20: b .
                });
    rig.load(0x1000, {
                         b(0x1000, 0x1000),  // 1000: b .           (reset: not used)
                         b(0x1004, 0x1100),  // 1004: b 0x1100      (undefined instruction)
                         b(0x1008, 0x1200),  // 1008: b 0x1200      (svc)
                         b(0x100C, 0x100C),  // 100C: b .           (prefetch abort)
                         mov_imm(9, 0x99),   // 1010: mov r9, #0x99 (data abort: must not run)
                         b(0x1014, 0x1014),  // 1014: b .
                     });
    rig.load(0x1100, {
                         mov_imm(7, 0x77),  // 1100: mov r7, #0x77
                         kMovsPcLr,         // 1104: movs pc, lr
                     });
    rig.load(0x1200, {
                         mov_imm(8, 0x88),  // 1200: mov r8, #0x88
                         kMovsPcLr,         // 1204: movs pc, lr
                     });
    RunResult r = rig.core.run(4);  // up to and including the udf
    CHECK(r.cycles == 4 && r.reason == StopReason::Budget);
    CHECK(rig.core.pc() == 0x1004 && rig.mode() == kUnd && rig.core.reg(14) == 0x10);
    CHECK((rig.core.cpsr() & 0xA0) == 0x80);  // I set, ARM state
    CHECK(rig.traced("undefined instruction at 0000000c"));
    r = rig.core.run(3);  // vector, handler, return
    CHECK(r.cycles == 3 && rig.core.pc() == 0x10 && rig.mode() == kSvcMode && rig.core.reg(7) == 0x77);
    r = rig.core.run(1);  // the svc
    CHECK(r.cycles == 1 && rig.core.pc() == 0x1008 && rig.mode() == kSvcMode && rig.core.reg(14) == 0x14);
    CHECK(rig.traced("svc at 00000010"));
    r = rig.core.run(3);
    CHECK(r.cycles == 3 && rig.core.pc() == 0x14 && rig.core.reg(8) == 0x88);
    CHECK(!rig.diag.stopped() && rig.core.instructions() == 11);

    // A load the bus does not answer is not an abort for the guest: it stops the run.
    r = rig.core.run(100);
    CHECK(r.reason == StopReason::Fault && r.cycles == 2);
    CHECK(rig.diag.report().kind == "bus fault" && rig.diag.report().pc == 0x1C && rig.said("40000000"));
    CHECK(rig.core.pc() == 0x1C && rig.mode() == kSvcMode && rig.core.reg(9) == 0);
    CHECK(!rig.traced("abort"));
}

// The secure world, the monitor, and the way down to the non-secure world.
TEST(arm_trustzone) {
    Rig rig;
    rig.load(0, {
                    b(0, 0x100),  // 000: b 0x100
                    b(4, 0x200),  // 004: b 0x200   (undefined instruction; the non-secure VBAR is 0 too)
                });
    rig.load(0x100, {
                        mrc(15, 0, 0, 1, 1, 0),   // 100: mrc p15, 0, r0, c1, c1, 0   (SCR: allowed here)
                        movw(1, 0x1000),          // 104: movw r1, #0x1000
                        mcr(15, 0, 1, 12, 0, 1),  // 108: mcr p15, 0, r1, c12, c0, 1  (MVBAR = 0x1000)
                        movw(3, 0x4000),          // 10C: movw r3, #0x4000
                        mcr(15, 0, 3, 2, 0, 0),   // 110: mcr p15, 0, r3, c2, c0, 0   (TTBR0, secure)
                        mov_imm(8, 0x11),         // 114: mov r8, #0x11
                        kSmc,                     // 118: smc #0
                        mov_imm(5, 0x55),         // 11C: mov r5, #0x55   (back here, non-secure)
                        movw(3, 0x8000),          // 120: movw r3, #0x8000
                        mcr(15, 0, 3, 2, 0, 0),   // 124: mcr p15, 0, r3, c2, c0, 0   (TTBR0, non-secure)
                        mrc(15, 0, 6, 1, 1, 0),   // 128: mrc p15, 0, r6, c1, c1, 0   (SCR: undefined now)
                        mov_imm(9, 0x99),         // 12C: mov r9, #0x99   (must not run)
                        b(0x130, 0x130),          // 130: b .
                    });
    rig.load(0x200, {
                        mov_imm(7, 0x77),  // 200: mov r7, #0x77
                        b(0x204, 0x204),   // 204: b .
                    });
    rig.load(0x1008, {b(0x1008, 0x1100)});  // 1008: b 0x1100   (the monitor's smc vector)
    rig.load(0x1100, {
                         mrc(15, 0, 2, 1, 1, 0),  // 1100: mrc p15, 0, r2, c1, c1, 0
                         orr_imm(2, 2, 1),        // 1104: orr r2, r2, #1
                         mcr(15, 0, 2, 1, 1, 0),  // 1108: mcr p15, 0, r2, c1, c1, 0  (SCR.NS = 1)
                         mov_imm(4, 0x44),        // 110C: mov r4, #0x44
                         kMovsPcLr,               // 1110: movs pc, lr
                     });
    CHECK(rig.core.secure());
    RunResult r = rig.core.run(8);  // up to and including the smc
    CHECK(r.cycles == 8 && r.reason == StopReason::Budget);
    CHECK(rig.core.pc() == 0x1008 && rig.mode() == kMon && rig.core.reg(14) == 0x11C);
    CHECK(rig.core.reg(8) == 0x11 && rig.core.secure() && rig.traced("smc at 00000118"));
    r = rig.core.run(4);  // the monitor, up to SCR.NS = 1: Monitor mode is secure whatever NS says
    CHECK(r.cycles == 4 && rig.core.pc() == 0x110C && (rig.cp15(0, 1, 1, 0) & 1) == 1 && rig.core.secure());
    CHECK(!rig.traced("non-secure"));
    r = rig.core.run(2);  // ... and back to the caller
    CHECK(r.cycles == 2 && rig.core.pc() == 0x11C && rig.mode() == kSvcMode && rig.core.reg(4) == 0x44);
    CHECK(!rig.core.secure() && rig.traced("non-secure world"));
    r = rig.core.run(4);  // up to and including the read of SCR
    CHECK(r.cycles == 4 && rig.core.pc() == 4 && rig.mode() == kUnd && rig.core.reg(14) == 0x12C);
    r = rig.core.run(10);
    CHECK(r.cycles == 10 && rig.core.reg(5) == 0x55 && rig.core.reg(7) == 0x77 && rig.core.reg(9) == 0);
    CHECK(!rig.core.secure() && !rig.diag.stopped());
    // TTBR0 is one register per world.
    CHECK(rig.cp15(0, 2, 0, 0, true) == 0x4000 && rig.cp15(0, 2, 0, 0, false) == 0x8000);
    // SCR itself is the same register whichever world is asked for.
    CHECK(rig.cp15(0, 1, 1, 0, true) == rig.cp15(0, 1, 1, 0, false));
}

// The two interrupt inputs, and sleeping in wfi.
TEST(arm_lines_and_sleep) {
    const std::initializer_list<std::uint32_t> vectors = {
        b(0, 0x100),     // 00: b 0x100
        b(4, 4),         // 04: b .
        b(8, 8),         // 08: b .
        b(0xC, 0xC),     // 0C: b .
        b(0x10, 0x10),   // 10: b .
        b(0x14, 0x14),   // 14: b .
        b(0x18, 0x500),  // 18: b 0x500   (IRQ)
        b(0x1C, 0x600),  // 1C: b 0x600   (FIQ)
    };
    const std::initializer_list<std::uint32_t> irq_handler = {
        add_imm(10, 10, 1),  // 500: add r10, r10, #1
        kSubsPcLr4,          // 504: subs pc, lr, #4
    };
    const std::initializer_list<std::uint32_t> fiq_handler = {
        add_imm(12, 12, 1),  // 600: add r12, r12, #1   (FIQ mode has its own r12)
        kSubsPcLr4,          // 604: subs pc, lr, #4
    };
    {
        Rig rig;
        rig.load(0, vectors);
        rig.load(0x100, {
                            kCpsieI,           // 100: cpsie i
                            add_imm(0, 0, 1),  // 104: add r0, r0, #1
                            b(0x108, 0x104),   // 108: b 0x104
                        });
        rig.load(0x200, {
                            kCpsieF,           // 200: cpsie f
                            add_imm(1, 1, 1),  // 204: add r1, r1, #1
                            b(0x208, 0x204),   // 208: b 0x204
                        });
        rig.load(0x500, irq_handler);
        rig.load(0x600, fiq_handler);
        // A line that is high while its mask bit is set waits.
        rig.core.set_irq(0, true);
        RunResult r = rig.core.run(1);
        CHECK(r.cycles == 1 && rig.core.pc() == 0x100 && rig.mode() == kSvcMode);
        // Unmasked, it is taken before the next instruction: the next one to run is the vector's.
        r = rig.core.run(1);  // cpsie i
        CHECK(r.cycles == 1 && r.reason == StopReason::Budget);
        r = rig.core.run(1);  // 18: b 0x500
        CHECK(r.cycles == 1 && rig.core.pc() == 0x500 && rig.mode() == kIrq && rig.core.reg(14) == 0x108);
        CHECK((rig.core.cpsr() & 0x80) == 0x80);  // I set on entry
        CHECK(rig.core.reg(0) == 0 && rig.core.instructions() == 3 && rig.traced("IRQ at 00000104"));
        // Still high when the handler returns: taken again, and the program gets nowhere.
        r = rig.core.run(3);  // add, subs, and the vector again
        CHECK(r.cycles == 3 && rig.core.pc() == 0x500 && rig.mode() == kIrq && rig.core.reg(14) == 0x108);
        r = rig.core.run(1);
        CHECK(rig.core.reg(10) == 2 && rig.core.reg(0) == 0);
        // Lowered: the handler returns and the program goes on.
        rig.core.set_irq(0, false);
        r = rig.core.run(5);  // subs; add, b, add, b
        CHECK(r.cycles == 5 && rig.core.pc() == 0x104 && rig.mode() == kSvcMode);
        CHECK(rig.core.reg(0) == 2 && rig.core.reg(10) == 2);

        // FIQ is the same with the F bit. It is still masked here.
        rig.core.set_irq(1, true);
        r = rig.core.run(2);
        CHECK(r.cycles == 2 && rig.core.reg(0) == 3 && rig.mode() == kSvcMode && !rig.traced("FIQ"));
        rig.core.set_reg(15, 0x200);
        r = rig.core.run(1);  // cpsie f
        r = rig.core.run(1);  // 1C: b 0x600
        CHECK(r.cycles == 1 && rig.core.pc() == 0x600 && rig.mode() == kFiq && rig.core.reg(14) == 0x208);
        CHECK((rig.core.cpsr() & 0xC0) == 0xC0 && rig.traced("FIQ at 00000204"));
        r = rig.core.run(3);  // add, subs, the vector again
        CHECK(r.cycles == 3 && rig.core.pc() == 0x600 && rig.mode() == kFiq && rig.core.reg(12) == 1);
        rig.core.set_irq(1, false);
        r = rig.core.run(6);  // add, subs; add, b, add, b
        CHECK(r.cycles == 6 && rig.core.pc() == 0x204 && rig.mode() == kSvcMode && rig.core.reg(1) == 2);
        CHECK(rig.core.reg(12) == 0 && rig.core.reg(10) == 2);  // back to the r12 of the other modes
        CHECK(!rig.diag.stopped());
    }
    {
        // With SCR.FIQ set an FIQ goes to the monitor's vectors.
        Rig rig;
        rig.load(0, vectors);
        rig.load(0x100, {
                            movw(1, 0x1000),          // 100: movw r1, #0x1000
                            mcr(15, 0, 1, 12, 0, 1),  // 104: mcr p15, 0, r1, c12, c0, 1  (MVBAR = 0x1000)
                            mrc(15, 0, 2, 1, 1, 0),   // 108: mrc p15, 0, r2, c1, c1, 0
                            orr_imm(2, 2, 4),         // 10C: orr r2, r2, #4
                            mcr(15, 0, 2, 1, 1, 0),   // 110: mcr p15, 0, r2, c1, c1, 0   (SCR.FIQ = 1)
                            kCpsieF,                  // 114: cpsie f
                            add_imm(0, 0, 1),         // 118: add r0, r0, #1
                            b(0x11C, 0x118),          // 11C: b 0x118
                        });
        rig.load(0x600, {b(0x600, 0x600)});     // 600: b .   (where the FIQ-mode vector leads: not used)
        rig.load(0x101C, {b(0x101C, 0x1200)});  // 101C: b 0x1200
        rig.load(0x1200, {
                             mov_imm(11, 0x77),  // 1200: mov r11, #0x77
                             b(0x1204, 0x1204),  // 1204: b .
                         });
        RunResult r = rig.core.run(9);
        CHECK(r.cycles == 9 && rig.core.pc() == 0x118 && rig.core.reg(0) == 1);
        rig.core.set_irq(1, true);
        r = rig.core.run(2);
        CHECK(r.cycles == 2 && rig.core.pc() == 0x1204 && rig.mode() == kMon && rig.core.reg(14) == 0x11C);
        CHECK(rig.core.reg(11) == 0x77 && rig.core.secure() && !rig.diag.stopped());
    }
    {
        // wfi: the run ends, the core is asleep, and an interrupt line wakes it.
        Rig rig;
        rig.load(0, vectors);
        rig.load(0x100, {
                            kCpsieI,            // 100: cpsie i
                            add_imm(0, 0, 1),   // 104: add r0, r0, #1
                            kWfi,               // 108: wfi
                            mov_imm(11, 0xBB),  // 10C: mov r11, #0xBB
                            b(0x110, 0x110),    // 110: b .
                        });
        rig.load(0x500, irq_handler);
        CHECK(!rig.core.halted());
        RunResult r = rig.core.run(100);
        CHECK(r.cycles == 4 && r.reason == StopReason::Sleep && rig.core.halted());
        CHECK(rig.core.pc() == 0x10C && rig.core.instructions() == 4);
        CHECK(rig.traced("sleep: wfi at 00000108") && !rig.traced("wake"));
        r = rig.core.run(100);
        CHECK(r.cycles == 0 && r.reason == StopReason::Sleep && rig.core.halted());
        // The lines are levels, looked at when the core is run: one that went up and
        // came down again in between was never seen, and the core sleeps on.
        rig.core.set_irq(0, true);
        rig.core.set_irq(0, false);
        r = rig.core.run(100);
        CHECK(r.cycles == 0 && r.reason == StopReason::Sleep && rig.core.halted() && rig.core.instructions() == 4);
        // A line that is high when the core is run wakes it, and the interrupt is taken first.
        rig.core.set_irq(0, true);
        CHECK(rig.core.halted());  // not run yet
        r = rig.core.run(1);       // 18: b 0x500
        CHECK(r.cycles == 1 && r.reason == StopReason::Budget && !rig.core.halted());
        CHECK(rig.core.pc() == 0x500 && rig.mode() == kIrq && rig.core.reg(14) == 0x110 && rig.core.reg(11) == 0);
        CHECK(rig.traced("wake") && rig.traced("IRQ at 0000010c"));
        rig.core.set_irq(0, false);
        r = rig.core.run(3);  // add, subs; mov r11
        CHECK(r.cycles == 3 && rig.core.pc() == 0x110 && rig.core.reg(11) == 0xBB && rig.core.reg(10) == 1);
        CHECK(rig.core.instructions() == 8 && !rig.diag.stopped());
    }
    {
        // A device that raises the line while the core is running (an interrupt
        // controller answering a write): the interrupt is taken before the instruction
        // after the write, and the write happens once.
        Rig rig;
        rig.load(0, vectors);
        rig.load(0x100, {
                            kCpsieI,           // 100: cpsie i
                            movw(2, 0x0000),   // 104: movw r2, #0
                            movt(2, 0xE000),   // 108: movt r2, #0xE000
                            str(0, 2, 0x10),   // 10C: str r0, [r2, #0x10]   (the device raises IRQ)
                            add_imm(0, 0, 1),  // 110: add r0, r0, #1
                            add_imm(0, 0, 1),  // 114: add r0, r0, #1
                            b(0x118, 0x114),   // 118: b 0x114
                        });
        rig.load(0x500, {
                            add_imm(10, 10, 1),  // 500: add r10, r10, #1
                            b(0x504, 0x504),     // 504: b .
                        });
        rig.dev->on_write = [&] { rig.core.set_irq(0, true); };
        RunResult r = rig.core.run(40);
        CHECK(r.cycles == 40 && r.reason == StopReason::Budget && rig.core.pc() == 0x504 && rig.mode() == kIrq);
        CHECK(rig.core.reg(14) == 0x114 && rig.core.reg(0) == 0 && rig.core.reg(10) == 1);
        CHECK(rig.dev->calls.size() == 1 && rig.core.instructions() == 40 && rig.traced("IRQ at 00000110"));
        // The same when the count ends on the write: the interrupt is the next run's first event.
        Rig cut;
        cut.load(0, vectors);
        cut.load(0x100, {
                            kCpsieI,           // 100: cpsie i
                            movw(2, 0x0000),   // 104: movw r2, #0
                            movt(2, 0xE000),   // 108: movt r2, #0xE000
                            str(0, 2, 0x10),   // 10C: str r0, [r2, #0x10]
                            add_imm(0, 0, 1),  // 110: add r0, r0, #1
                        });
        cut.dev->on_write = [&] { cut.core.set_irq(0, true); };
        r = cut.core.run(5);
        CHECK(r.cycles == 5 && r.reason == StopReason::Budget && cut.dev->calls.size() == 1 && cut.core.reg(0) == 0);
        r = cut.core.run(1);  // 18: b 0x500
        CHECK(r.cycles == 1 && cut.core.pc() == 0x500 && cut.mode() == kIrq && cut.core.reg(14) == 0x114 &&
              cut.core.reg(0) == 0);
        CHECK(cut.dev->calls.size() == 1 && cut.core.instructions() == 6);
    }
}

constexpr std::uint32_t kWfe = 0xE320F002u, kSev = 0xE320F004u;

// wfe and the event register: a set register is used up and the core goes on; a clear
// one puts it to sleep until the register is set.
TEST(arm_wfe_event_register) {
    const std::initializer_list<std::uint32_t> program = {
        kWfe,              // 00: wfe
        add_imm(0, 0, 1),  // 04: add r0, r0, #1
        kWfe,              // 08: wfe
        add_imm(0, 0, 1),  // 0C: add r0, r0, #1
        b(0x10, 0x10),     // 10: b .
    };
    {
        Rig rig;
        rig.load(0, program);
        RunResult r = rig.core.run(100);
        CHECK(r.cycles == 1 && r.reason == StopReason::Sleep && rig.core.halted() && rig.core.pc() == 4);
        CHECK(rig.traced("sleep: wfe at 00000000") && !rig.traced("wake"));
        for (int i = 0; i < 3; i++) {
            CHECK(rig.core.stays_asleep());
            r = rig.core.run(100);
            CHECK(r.cycles == 0 && r.reason == StopReason::Sleep && rig.core.halted() && rig.core.reg(0) == 0);
            rig.core.set_irq(0, i == 0);  // a line that the core masks does not end a wfe
            rig.core.set_irq(1, i == 1);
        }
        rig.core.signal_event();
        CHECK(!rig.core.stays_asleep());
        r = rig.core.run(1);
        CHECK(r.cycles == 1 && r.reason == StopReason::Budget && rig.core.reg(0) == 1 && !rig.core.halted());
        CHECK(rig.traced("wake: event"));
        r = rig.core.run(100);  // the register was used up: the second wfe sleeps
        CHECK(r.cycles == 1 && r.reason == StopReason::Sleep && rig.core.reg(0) == 1 && rig.core.instructions() == 3);
    }
    {
        // Signalled before it gets there, and twice: one wfe goes on, the next sleeps.
        Rig rig;
        rig.load(0, program);
        rig.core.signal_event();
        rig.core.signal_event();
        const RunResult r = rig.core.run(100);
        CHECK(r.cycles == 3 && r.reason == StopReason::Sleep && rig.core.reg(0) == 1 && rig.core.pc() == 0xC);
    }
    {
        // Reset forgets it, and wakes the core.
        Rig rig;
        rig.load(0, program);
        rig.core.signal_event();
        rig.core.reset();
        RunResult r = rig.core.run(100);
        CHECK(r.cycles == 1 && r.reason == StopReason::Sleep);
        rig.core.reset();
        CHECK(!rig.core.halted() && rig.core.pc() == 0);
        // An event does not wake a wfi, and is still there for the wfe after it.
        Rig wfi;
        wfi.load(0, {
                        kWfi,     // 0: wfi
                        kWfe,     // 4: wfe
                        b(8, 8),  // 8: b .
                    });
        CHECK(wfi.core.run(5).reason == StopReason::Sleep);
        wfi.core.signal_event();
        r = wfi.core.run(5);
        CHECK(r.cycles == 0 && r.reason == StopReason::Sleep);
        wfi.core.set_irq(0, true);  // masked: it wakes the wfi all the same
        r = wfi.core.run(2);
        CHECK(r.cycles == 2 && r.reason == StopReason::Budget && wfi.core.pc() == 8);
    }
}

// sev tells the host, once, and ends the run so that the host can wake other cores.
TEST(arm_sev_reported) {
    Rig rig;
    rig.load(0, {
                    kSev,              // 00: sev
                    add_imm(0, 0, 1),  // 04: add r0, r0, #1
                    add_imm(0, 0, 1),  // 08: add r0, r0, #1
                    b(0xC, 0xC),       // 0C: b .
                });
    unsigned told = 0;
    rig.core.on_sev = [&] { ++told; };
    RunResult r = rig.core.run(3);
    CHECK(r.cycles == 1 && r.reason == StopReason::Budget && told == 1 && rig.core.pc() == 4 && rig.core.reg(0) == 0);
    r = rig.core.run(3);
    CHECK(r.cycles == 3 && told == 1 && rig.core.reg(0) == 2 && rig.core.instructions() == 4);

    // The host may say that nobody has to be told before the core goes on.
    Rig on;
    on.load(0, {kSev, add_imm(0, 0, 1), add_imm(0, 0, 1), b(0xC, 0xC)});
    on.core.on_sev = [&] { on.core.sev_ends_nothing(); };
    r = on.core.run(3);
    CHECK(r.cycles == 3 && r.reason == StopReason::Budget && on.core.reg(0) == 2);

    // A core's own sev sets its own register; nobody has to be listening.
    Rig own;
    own.load(0, {
                    kSev,              // 00: sev
                    kWfe,              // 04: wfe
                    add_imm(0, 0, 1),  // 08: add r0, r0, #1
                    b(0xC, 0),         // 0C: b 0
                });
    for (int i = 0; i < 40; i++)
        CHECK(own.core.run(1).reason == StopReason::Budget);
    CHECK(own.core.instructions() == 40 && own.core.reg(0) == 10);
    for (int i = 0; i < 10; i++)
        CHECK(own.core.run(100).reason == StopReason::Budget);  // each ends at the sev
    CHECK(own.core.instructions() == 40 + 1 + 9 * 4);

    // What the receiver throws comes out of run.
    Rig bad;
    bad.load(0, {kSev, b(4, 4)});
    bad.core.on_sev = [] { throw std::runtime_error("receiver"); };
    CHECK(throws<std::runtime_error>([&] { bad.core.run(5); }));
}

// Every encoding of the two, conditional ones among them.
TEST(arm_wfe_encodings) {
    struct Case {
        const char* what;
        bool thumb;
        std::uint32_t setup, first, second;  // three words at 0x100: setup, then the instruction
        std::uint64_t before;                // instructions up to and including the wfe or sev
        bool sleeps, sev;
    };
    const std::uint32_t kCmpEq = 0xE1500000u;  // cmp r0, r0
    const std::uint32_t kCmpNe = 0xE3500001u;  // cmp r0, #1   (r0 is 0)
    const std::uint32_t kNop = 0xE320F000u;
    const std::uint32_t t_eq = thumb(0x4280, 0xBF00);  // cmp r0, r0; nop
    const std::uint32_t t_ne = thumb(0x2801, 0xBF00);  // cmp r0, #1; nop
    const Case cases[] = {
        {"wfe", false, kNop, kWfe, kNop, 2, true, false},
        {"sev", false, kNop, kSev, kNop, 2, false, true},
        {"wfene, not taken", false, kCmpEq, 0x1320F002u, kNop, 2, false, false},
        {"wfene, taken", false, kCmpNe, 0x1320F002u, kNop, 2, true, false},
        {"sevne, not taken", false, kCmpEq, 0x1320F004u, kNop, 2, false, false},
        {"sevne, taken", false, kCmpNe, 0x1320F004u, kNop, 2, false, true},
        {"thumb wfe", true, t_eq, thumb(0xBF20, 0xBF00), thumb(0xBF00, 0xBF00), 3, true, false},
        {"thumb sev", true, t_eq, thumb(0xBF40, 0xBF00), thumb(0xBF00, 0xBF00), 3, false, true},
        {"wfe.w", true, t_eq, thumb(0xF3AF, 0x8002), thumb(0xBF00, 0xBF00), 3, true, false},
        {"sev.w", true, t_eq, thumb(0xF3AF, 0x8004), thumb(0xBF00, 0xBF00), 3, false, true},
        {"it ne; wfene, not taken", true, t_eq, thumb(0xBF18, 0xBF20), thumb(0xBF00, 0xBF00), 4, false, false},
        {"it ne; wfene, taken", true, t_ne, thumb(0xBF18, 0xBF20), thumb(0xBF00, 0xBF00), 4, true, false},
        {"it ne; sevne, not taken", true, t_eq, thumb(0xBF18, 0xBF40), thumb(0xBF00, 0xBF00), 4, false, false},
        {"it ne; sevne, taken", true, t_ne, thumb(0xBF18, 0xBF40), thumb(0xBF00, 0xBF00), 4, false, true},
    };
    for (const Case& c : cases) {
        Rig rig;
        rig.load(0x100, {c.setup, c.first, c.second, c.second, c.second, c.second});
        rig.core.set_reg(15, 0x100 | (c.thumb ? 1 : 0));
        unsigned told = 0;
        rig.core.on_sev = [&] { ++told; };
        const RunResult r = rig.core.run(c.before + 1);
        const bool ends = c.sleeps || c.sev;
        if (r.reason != (c.sleeps ? StopReason::Sleep : StopReason::Budget) || r.cycles != c.before + (ends ? 0 : 1) ||
            told != (c.sev ? 1u : 0u) || rig.core.halted() != c.sleeps || rig.traced("exception")) {
            throw TestFailure(std::string(c.what) + ": ran " + std::to_string(r.cycles) + ", told " +
                              std::to_string(told));
        }
        // Woken, it goes on after the instruction.
        if (!ends)
            continue;
        rig.core.signal_event();
        const RunResult on = rig.core.run(2);
        if (on.cycles != 2 || on.reason != StopReason::Budget || rig.core.halted())
            throw TestFailure(std::string(c.what) + ": did not go on");
    }
}

// The two in the middle of a Thumb IT block: the run ends right after them, and goes on
// with what is left of the block. An instruction of the block that is skipped counts.
TEST(arm_events_in_it_block) {
    for (const bool sev : {true, false}) {
        Rig rig;
        rig.load(0x100, {
                            thumb(0x4280, 0xBF06),                 // 100: cmp r0, r0; itte eq
                            thumb(sev ? 0xBF40 : 0xBF20, 0x3101),  // 104: seveq or wfeeq; addeq r1, #1
                            thumb(0x3201, 0x3301),                 // 108: addne r2, #1; adds r3, #1
                            thumb(0xE7FE, 0xBF00),                 // 10C: b .
                        });
        rig.core.set_reg(15, 0x101);
        unsigned told = 0;
        rig.core.on_sev = [&] { ++told; };
        RunResult r = rig.core.run(100);
        CHECK(r.cycles == 3 && r.reason == (sev ? StopReason::Budget : StopReason::Sleep));
        CHECK(told == (sev ? 1u : 0u) && rig.core.pc() == 0x106 && rig.core.reg(1) == 0);
        rig.core.signal_event();
        r = rig.core.run(3);
        CHECK(r.cycles == 3 && r.reason == StopReason::Budget && rig.core.pc() == 0x10C);
        CHECK(rig.core.reg(1) == 1 && rig.core.reg(2) == 0 && rig.core.reg(3) == 1);
    }
}

// An interrupt line ends a wfe only when the guest would take the interrupt.
TEST(arm_wfe_interrupts) {
    for (unsigned line = 0; line < 2; line++) {
        const std::uint32_t vector = line ? 0x1C : 0x18;
        const std::uint32_t mode = line ? kFiq : kIrq;
        for (const bool masked : {true, false}) {
            Rig rig;
            for (std::uint32_t at = 0; at < 0x20; at += 4)
                rig.load(at, {b(at, at == 0 ? 0x100 : at)});
            const std::uint32_t cpsie = line ? kCpsieF : kCpsieI;
            rig.load(0x100, {
                                masked ? mov_imm(1, 0) : cpsie,  // 100: mov r1, #0 or cpsie
                                kWfe,                            // 104: wfe
                                add_imm(0, 0, 1),                // 108: add r0, r0, #1
                                b(0x10C, 0x10C),                 // 10C: b .
                            });
            RunResult r = rig.core.run(100);
            CHECK(r.cycles == 3 && r.reason == StopReason::Sleep);
            rig.core.set_irq(line, true);
            r = rig.core.run(1);
            if (masked) {
                CHECK(r.cycles == 0 && r.reason == StopReason::Sleep && rig.core.halted());
                rig.core.signal_event();  // the event still does
                r = rig.core.run(1);
                CHECK(r.cycles == 1 && rig.core.pc() == 0x10C && rig.core.reg(0) == 1 && rig.mode() == kSvcMode);
            } else {
                CHECK(r.cycles == 1 && r.reason == StopReason::Budget && rig.mode() == mode);
                CHECK(rig.core.pc() == vector && rig.core.reg(14) == 0x10C && rig.core.reg(0) == 0);
            }
            // The other line, masked, does not wake it either: a wfe with a line already high sleeps.
            Rig early;
            early.load(0, {kWfe, b(4, 4)});
            early.core.set_irq(line, true);
            r = early.core.run(5);
            CHECK(r.cycles == 1 && r.reason == StopReason::Sleep && early.core.halted());
        }
    }
}

// Thumb-2, VFP and NEON, as compiled code uses them.
TEST(arm_thumb2_vfp_neon) {
    {
        Rig rig;
        rig.load(0, {
                        0xFA00003Eu,  // 000: blx 0x100   (to Thumb)
                        b(4, 4),      // 004: b .
                    });
        rig.load(0x100, {
                            t2_movw(1, 0x5678),     // 100: movw r1, #0x5678
                            t2_movt(1, 0x1234),     // 104: movt r1, #0x1234
                            t2_movw(2, 0x9000),     // 108: movw r2, #0x9000
                            t2_movw(3, 0xCAFE),     // 10C: movw r3, #0xCAFE
                            thumb(0xE9C2, 0x1300),  // 110: strd r1, r3, [r2]
                            thumb(0xE9D2, 0x4500),  // 114: ldrd r4, r5, [r2]
                            thumb(0x428C,           // 118: cmp r4, r1
                                  0xBF0C),          // 11A: ite eq
                            thumb(0x2021,           // 11C: moveq r0, #0x21
                                  0x2099),          // 11E: movne r0, #0x99
                            thumb(0xB10E,           // 120: cbz r6, 0x126
                                  0x3040),          // 122: adds r0, #0x40   (skipped)
                            thumb(0xBF00,           // 124: nop              (skipped)
                                  0x4428),          // 126: add r0, r5
                            thumb(0x4770,           // 128: bx lr
                                  0xBF00),          // 12A: nop
                        });
        RunResult r = rig.core.run(1);
        CHECK(r.cycles == 1 && rig.core.pc() == 0x100 && (rig.core.cpsr() & 0x20) && rig.core.reg(14) == 4);
        r = rig.core.run(100);
        CHECK(r.reason == StopReason::Budget && !rig.diag.stopped());
        CHECK(rig.core.pc() == 4 && (rig.core.cpsr() & 0x20) == 0 && rig.mode() == kSvcMode);
        CHECK(rig.core.reg(1) == 0x12345678 && rig.core.reg(4) == 0x12345678 && rig.core.reg(5) == 0xCAFE);
        CHECK(rig.mem32(0x9000) == 0x12345678 && rig.mem32(0x9004) == 0xCAFE);
        CHECK(rig.core.reg(0) == 0x21 + 0xCAFE);
    }
    const std::uint32_t kVaddD2D0D1 = 0xEE302B01u;  // vadd.f64 d2, d0, d1
    {
        // Until the guest enables the coprocessors, a VFP instruction is undefined.
        Rig rig;
        rig.load(0, {
                        b(0, 0x200),  // 000: b 0x200
                        b(4, 4),      // 004: b .
                    });
        rig.load(0x200, {kVaddD2D0D1});  // 200: vadd.f64 d2, d0, d1
        RunResult r = rig.core.run(2);
        CHECK(r.cycles == 2 && rig.core.pc() == 4 && rig.mode() == kUnd && rig.core.reg(14) == 0x204);
        // CPACR alone is not enough: FPEXC.EN is still clear.
        Rig half;
        half.load(0,
                  {
                      mov_imm(0, 0x60F),       // 000: mov r0, #0x00F00000
                      mcr(15, 0, 0, 1, 0, 2),  // 004: mcr p15, 0, r0, c1, c0, 2   (CPACR: cp10 and cp11, full access)
                      kVaddD2D0D1,             // 008: vadd.f64 d2, d0, d1
                  });
        r = half.core.run(2);
        CHECK(r.cycles == 2 && half.cp15(0, 1, 0, 2) == 0x00F00000);
        r = half.core.run(1);
        CHECK(r.cycles == 1 && half.core.pc() == 4 && half.mode() == kUnd && half.core.reg(14) == 0xC);
    }
    {
        Rig rig;
        rig.load(0, {
                        b(0, 0x200),  // 000: b 0x200
                        b(4, 4),      // 004: b .
                    });
        rig.load(0x200, {
                            mov_imm(0, 0x60F),       // 200: mov r0, #0x00F00000
                            mcr(15, 0, 0, 1, 0, 2),  // 204: mcr p15, 0, r0, c1, c0, 2   (CPACR)
                            mov_imm(0, 0x101),       // 208: mov r0, #0x40000000
                            0xEEE80A10u,             // 20C: vmsr fpexc, r0              (FPEXC.EN)
                            mov_imm(0, 0x403),       // 210: mov r0, #0x03000000
                            0xEEE10A10u,             // 214: vmsr fpscr, r0              (default NaN, flush to zero)
                            0xEEF16A10u,             // 218: vmrs r6, fpscr
                            movw(1, 0x9000),         // 21C: movw r1, #0x9000
                            0xED910B00u,             // 220: vldr d0, [r1]
                            0xED911B02u,             // 224: vldr d1, [r1, #8]
                            kVaddD2D0D1,             // 228: vadd.f64 d2, d0, d1
                            0xED812B04u,             // 22C: vstr d2, [r1, #16]
                            movw(2, 0x000F),         // 230: movw r2, #0x000F
                            movt(2, 0x00F0),         // 234: movt r2, #0x00F0
                            mov_imm(3, 0x11),        // 238: mov r3, #0x11
                            0xEEA02B90u,             // 23C: vdup.32 q8, r2
                            0xEEE23B90u,             // 240: vdup.8 q9, r3
                            0xF26041F2u,             // 244: vorr q10, q8, q9
                            0xEDC14B06u,             // 248: vstr d20, [r1, #24]
                            0xEDC15B08u,             // 24C: vstr d21, [r1, #32]
                            b(0x250, 0x250),         // 250: b .
                        });
        rig.load(0x9000, {0x00000000, 0x3FF80000,    // 1.5
                          0x00000000, 0x40020000});  // 2.25
        const RunResult r = rig.core.run(22);
        CHECK(r.cycles == 22 && r.reason == StopReason::Budget && rig.core.pc() == 0x250 && rig.mode() == kSvcMode);
        CHECK(rig.core.reg(6) == 0x03000000);
        CHECK(rig.mem32(0x9010) == 0 && rig.mem32(0x9014) == 0x400E0000);  // 3.75
        for (std::uint32_t at = 0x9018; at < 0x9028; at += 4)
            CHECK(rig.mem32(at) == 0x11F1111F);
        CHECK(!rig.diag.stopped());
    }
}

// The Cortex-A9's VFP has no vectors, by its manual: with a length in FPSCR a calculation is undefined, and FPEXC.DEX
// says so. What only moves, and NEON, goes on.
TEST(arm_vfp_has_no_vectors) {
    constexpr std::uint32_t kEnable = 1u << 30;
    constexpr std::uint32_t kDex = 1u << 29;
    constexpr std::uint32_t kLength = 1u << 16;
    constexpr std::uint32_t kStride = 3u << 20;
    struct Case {
        std::uint32_t word = 0;
        bool calculates = false;
    };
    constexpr std::array<Case, 12> kCases = {{
        {0xEE38'4A0C, true},   // vadd.f32 s8, s16, s24
        {0xEE30'0A81, true},   // vadd.f32 s0, s1, s2: registers that are never a vector
        {0xEE31'2B00, true},   // vadd.f64 d2, d1, d0
        {0xEEB4'4A48, true},   // vcmp.f32 s8, s16
        {0xEEB0'4A48, true},   // vmov.f32 s8, s16
        {0xEEB7'4A00, true},   // vmov.f32 s8, #1.0
        {0xEEB8'4A48, true},   // vcvt.f32.u32 s8, s16
        {0x0E38'4A0C, false},  // vaddeq.f32 s8, s16, s24, skipped
        {0xED95'4A00, false},  // vldr s8, [r5]
        {0xEE04'0A10, false},  // vmov s8, r0
        {0xEEF1'2A10, false},  // vmrs r2, fpscr
        {0xF220'4842, false},  // vadd.i32 q2, q0, q1
    }};
    for (const std::uint32_t fpscr : {0u, kStride, kLength, kLength | kStride}) {
        for (const Case& c : kCases) {
            for (const bool is_thumb : {false, true}) {
                if (is_thumb && c.word >> 28 != 0xE)
                    continue;
                Rig rig;
                rig.load(0, {b(0, 0x100), b(4, 0x300)});
                rig.load(0x100, {mov_imm(0, 0x60F), mcr(15, 0, 0, 1, 0, 2), mov_imm(0, 0x101), 0xEEE8'0A10,
                                 0xEEE1'1A10 /* vmsr fpscr, r1 */, 0xEEF7'3A10 /* vmrs r3, mvfr0 */, bx(6)});
                rig.load(0x200, {is_thumb ? thumb(c.word >> 16 & 0xFFFF, c.word & 0xFFFF) : c.word,
                                 is_thumb ? 0x4738u /* bx r7 */ : bx(7)});
                // vmrs r4, fpexc; vmsr fpexc, r0; vmrs r8, fpexc
                rig.load(0x300, {0xEEF8'4A10, 0xEEE8'0A10, 0xEEF8'8A10, b(0x30C, 0x30C)});
                rig.core.set_reg(1, fpscr);
                rig.core.set_reg(5, 0x1000);
                rig.core.set_reg(6, 0x200 | (is_thumb ? 1 : 0));
                rig.core.set_reg(7, 0x300);
                rig.core.set_cpsr(rig.core.cpsr() & ~(1u << 30));
                rig.core.run(20);
                const bool refused = c.calculates && (fpscr & kLength);
                const std::string what = hex_digits(c.word, 8) + ", fpscr " + hex_digits(fpscr, 8);
                if (rig.diag.stopped() || rig.core.pc() != 0x30C || (rig.mode() == kUnd) != refused ||
                    rig.core.reg(4) != (refused ? kEnable | kDex : kEnable) || rig.core.reg(8) != kEnable ||
                    rig.core.reg(3) != 0x1011'0222) {
                    throw TestFailure(what);
                }
            }
        }
    }
}

// The MMU with short descriptors: the address space split between TTBR0 and TTBR1,
// the simplified access model (AFE), domains as clients.
// Going from one address space, or one set of domain rights, to another and back: each
// has its own translations, an invalidation reaches those that are not current, and so
// does the first translation of code in a page that another space could write freely.
TEST(arm_address_spaces_kept) {
    Rig rig;
    for (const std::uint32_t l1 : {0x4000u, 0x8000u}) {
        rig.load(l1, {0x00000402,                          // 0x000xxxxx: itself, domain 0
                      l1 == 0x4000 ? 0xC021u : 0xC421u});  // 0x001xxxxx: pages, domain 1
    }
    rig.load(0xC000, {0x0000D812, 0x0000F812});  // the first space's pages, not global
    rig.load(0xC400, {0x0000E812, 0x0000F812});  // the second's
    rig.load(0xD000, {0xAAAA});
    rig.load(0xE000, {0xBBBB});
    rig.load(0xF080, {mov_imm(9, 1), bx(14)});
    rig.load(0, {b(0, 0x100), b(4, 4), b(8, 8), b(0xC, 0xC), b(0x10, 0x80)});
    rig.load(0x80, {add_imm(10, 10, 1), kSubsPcLr4});  // a data abort: counted, and the instruction skipped
    std::vector<std::uint32_t> p;
    const auto op = [&](std::uint32_t word) { p.push_back(word); };
    const auto space = [&](std::uint32_t asid) {
        op(movw(0, asid == 1 ? 0x4000 : 0x8000));
        op(mcr(15, 0, 0, 2, 0, 0));  // TTBR0
        op(movw(0, asid));
        op(mcr(15, 0, 0, 13, 0, 1));  // CONTEXTIDR
    };
    const auto rights = [&](std::uint32_t dacr) {
        op(movw(0, dacr));
        op(mcr(15, 0, 0, 3, 0, 0));
    };
    op(movw(13, 0xB000));
    rights(5);
    space(1);
    op(mrc(15, 0, 0, 1, 0, 0));
    op(orr_imm(0, 0, 1));      // M
    op(orr_imm(0, 0, 0x202));  // AFE
    op(mcr(15, 0, 0, 1, 0, 0));
    op(movw(1, 0));
    op(movt(1, 0x0010));  // r1 = 0x00100000
    op(movw(7, 0x1080));
    op(movt(7, 0x0010));  // r7 = 0x00101080, the routine
    op(ldr(4, 1, 0));     // the first space
    op(ldr(8, 7, 0));
    op(str(8, 7, 0));  // its page of the routine can be written
    space(2);
    op(ldr(5, 1, 0));  // the second
    op(0xE12FFF37);    // blx r7
    op(add_imm(11, 9, 0));
    space(1);
    op(ldr(6, 1, 0));  // the first again
    op(movw(8, 0x9002));
    op(movt(8, 0xE3A0));  // mov r9, #2
    op(str(8, 7, 0));
    space(2);
    op(0xE12FFF37);  // blx r7: the new routine
    op(movw(2, 0xC000));
    op(movw(3, 0xE812));
    op(str(3, 2, 0));  // the first space's page is now the second's
    op(movw(0, 0x0001));
    op(movt(0, 0x0010));
    op(mcr(15, 0, 0, 8, 7, 1));  // TLBIMVA: 0x00100000 of space 1
    space(1);
    op(ldr(12, 1, 0));
    rights(1);  // domain 1: no access
    op(ldr(2, 1, 0));
    rights(5);
    op(ldr(3, 1, 0));
    rights(1);
    op(ldr(2, 1, 0));
    op(b(static_cast<std::uint32_t>(0x100 + 4 * p.size()), static_cast<std::uint32_t>(0x100 + 4 * p.size())));
    for (std::size_t i = 0; i < p.size(); i++)
        rig.load(static_cast<std::uint32_t>(0x100 + 4 * i), {p[i]});
    CHECK(rig.core.run(200).reason == StopReason::Budget && !rig.diag.stopped());
    CHECK(rig.core.pc() == 0x100 + 4 * (p.size() - 1));
    CHECK(rig.core.reg(4) == 0xAAAA && rig.core.reg(5) == 0xBBBB && rig.core.reg(6) == 0xAAAA);
    CHECK(rig.core.reg(11) == 1 && rig.core.reg(9) == 2);
    CHECK(rig.core.reg(12) == 0xBBBB);
    CHECK(rig.core.reg(3) == 0xBBBB && rig.core.reg(10) == 2);
}

// Three spaces entered in changing order: each time the one the registers name, not the one that came after this one
// before, and nothing of what an invalidation of everything has reached.
TEST(arm_address_spaces_in_any_order) {
    Rig rig;
    for (std::uint32_t n = 0; n < 3; n++) {
        rig.load(0x4000 + 0x80 * n,
                 {0x00000402, 0xC021 + 0x400 * n});               // 0x000xxxxx: itself; 0x001xxxxx: pages, domain 1
        rig.load(0xC000 + 0x400 * n, {0x0000D812 + 0x1000 * n});  // not global
        rig.load(0xD000 + 0x1000 * n, {0xA0 + n});
    }
    std::vector<std::uint32_t> p;
    const auto op = [&](std::uint32_t word) { p.push_back(word); };
    const auto read = [&](std::uint32_t space, unsigned to) {
        op(movw(0, 0x4000 + 0x80 * space));
        op(mcr(15, 0, 0, 2, 0, 0));  // TTBR0
        op(movw(0, space + 1));
        op(mcr(15, 0, 0, 13, 0, 1));  // CONTEXTIDR
        op(ldr(to, 1, 0));
    };
    op(mov_imm(0, 7));
    op(mcr(15, 0, 0, 2, 0, 2));  // TTBCR.N: TTBR0 is for the first 32 MB
    op(mov_imm(0, 5));
    op(mcr(15, 0, 0, 3, 0, 0));  // DACR
    op(movw(0, 0x4000));
    op(mcr(15, 0, 0, 2, 0, 0));
    op(mrc(15, 0, 0, 1, 0, 0));
    op(orr_imm(0, 0, 1));      // M
    op(orr_imm(0, 0, 0x202));  // AFE
    op(mcr(15, 0, 0, 1, 0, 0));
    op(movw(1, 0));
    op(movt(1, 0x0010));  // r1 = 0x00100000
    unsigned to = 2;
    for (const std::uint32_t space : {0u, 1u, 0u, 2u, 0u, 1u, 2u, 0u})
        read(space, to++);
    op(movw(0, 0xC400));
    op(movw(10, 0xF812));
    op(str(10, 0, 0));           // the second space's page is now the third's
    op(mcr(15, 0, 0, 8, 7, 0));  // TLBIALL
    read(1, 10);
    const auto end = static_cast<std::uint32_t>(0x100 + 4 * p.size());
    op(b(end, end));
    rig.load(0, {b(0, 0x100)});
    for (std::size_t i = 0; i < p.size(); i++)
        rig.load(static_cast<std::uint32_t>(0x100 + 4 * i), {p[i]});
    CHECK(rig.core.run(200).reason == StopReason::Budget && !rig.diag.stopped() && rig.core.pc() == end);
    const std::uint32_t expected[] = {0xA0, 0xA1, 0xA0, 0xA2, 0xA0, 0xA1, 0xA2, 0xA0, 0xA2};
    for (unsigned i = 0; i < std::size(expected); i++)
        CHECK(rig.core.reg(2 + i) == expected[i]);
}

// A shift by a register, with flags: the result and the carry for every amount that is a case of its own; the carry
// stays with none, and only the register's low byte counts. And RBIT.
TEST(arm_shifts_by_register) {
    const std::uint32_t values[] = {0x80000001, 0x7FFFFFFE, 0xA5C30F96, 0, 0xFFFFFFFF};
    const std::uint32_t amounts[] = {0, 1, 7, 31, 32, 33, 62, 63, 64, 65, 128, 255, 256, 0xFFFFFF00, 0xABCDEF20};
    Rig rig;
    rig.load(0, {
                    0xE128F003,  // 00: msr cpsr_f, r3
                    0xE1B04211, 0xE10F5000,
                    0xE128F003,  // 04: lsls r4, r1, r2; mrs r5, cpsr; again
                    0xE1B06231, 0xE10F7000,
                    0xE128F003,  // 10: lsrs r6, r1, r2
                    0xE1B08251, 0xE10F9000,
                    0xE128F003,                                      // 1C: asrs r8, r1, r2
                    0xE1B0A271, 0xE10FB000, 0xE6FFCF31, b(0x34, 0),  // 28: rors r10, r1, r2; rbit r12, r1
                });
    for (const std::uint32_t x : values) {
        for (const std::uint32_t amount : amounts) {
            for (const std::uint32_t before : {0u, 0x20000000u, 0x30000000u}) {
                rig.core.set_reg(1, x);
                rig.core.set_reg(2, amount);
                rig.core.set_reg(3, before);
                CHECK(rig.core.run(14).cycles == 14 && rig.core.pc() == 0 && !rig.diag.stopped());
                const unsigned n = amount & 0xFF;
                std::uint32_t reversed = 0;
                for (unsigned i = 0; i < 32; i++)
                    reversed |= (x >> i & 1) << (31 - i);
                CHECK(rig.core.reg(12) == reversed);
                for (unsigned kind = 0; kind < 4; kind++) {
                    // One place at a time, as the manual says it.
                    std::uint32_t result = x;
                    std::uint32_t carry = before >> 29 & 1;
                    for (unsigned i = 0; i < n; i++) {
                        carry = kind == 0 ? result >> 31 : result & 1;
                        result = kind == 0 ? result << 1 : result >> 1;
                        if (kind == 2)
                            result |= (x >> 31) << 31;
                        if (kind == 3)
                            result |= carry << 31;
                    }
                    const std::uint32_t flags =
                        (result & 0x80000000) | (result ? 0 : 0x40000000) | carry << 29 | (before & 0x10000000);
                    CHECK(rig.core.reg(4 + 2 * kind) == result && (rig.core.reg(5 + 2 * kind) & 0xF0000000) == flags);
                }
            }
        }
    }
}

// Data and code in one page, written to again and again: what is written beside the code leaves it alone, and a write
// into code that came later, or that has changed before, is seen.
TEST(arm_writes_beside_code) {
    Rig rig;
    const std::uint32_t routine[] = {0x1100, 0x1200, 0x1300};
    for (const std::uint32_t at : routine)
        rig.load(at, {mov_imm(9, 1), bx(14)});
    std::vector<std::uint32_t> p;
    const auto op = [&](std::uint32_t word) { p.push_back(word); };
    unsigned sum = 0;
    unsigned calls = 0;
    std::uint32_t now[] = {1, 1, 1};
    const auto beside = [&](unsigned times) {
        op(movw(1, 0x1800));
        for (unsigned i = 0; i < times; i++)
            op(str(1, 1, 0));
    };
    const auto call = [&](unsigned n) {
        op(movw(7, routine[n]));
        op(0xE12FFF37);  // blx r7
        op(0xE089908A);  // add r9, r9, r10, lsl #1
        op(0xE1A0A009);  // mov r10, r9
        sum = now[n] + 2 * sum;
        calls++;
    };
    const auto change = [&](unsigned n, std::uint32_t value) {
        op(movw(7, routine[n]));
        op(movw(8, 0x9000 + value));
        op(movt(8, 0xE3A0));  // mov r9, #value
        op(str(8, 7, 0));
        now[n] = value;
    };
    op(mov_imm(10, 0));
    call(0);
    beside(12);
    call(1);  // code that comes when the writes are known
    beside(2);
    change(1, 2);
    call(1);
    call(0);
    change(0, 3);
    beside(1);
    call(2);
    call(0);
    change(0, 0);
    change(1, 1);
    change(2, 3);
    call(2);
    call(1);
    call(0);
    beside(3);
    change(2, 2);
    call(2);
    const auto end = static_cast<std::uint32_t>(4 * p.size());
    op(b(end, end));
    for (std::size_t i = 0; i < p.size(); i++)
        rig.load(static_cast<std::uint32_t>(4 * i), {p[i]});
    CHECK(rig.core.run(300).reason == StopReason::Budget && !rig.diag.stopped() && rig.core.pc() == end);
    CHECK(calls == 10 && rig.core.reg(10) == sum && rig.mem32(0x1800) == 0x1800);
}

// The stack is where aligned addresses are taken for granted, and halfwords are: those that are unaligned all the same,
// within a page and from one to the next, whose memory is somewhere else, are as good.
TEST(arm_unaligned_stack) {
    Rig rig;
    rig.load(0x4000, {0x00000402, 0x0000C001});  // 0x000xxxxx: itself; 0x001xxxxx: pages
    rig.load(0xC000,
             {0x0000E052, 0x0000D052});  // 0x00100xxx is at 0xE000, and 0x00101xxx in front of it: normal memory
    std::array<std::uint8_t, 0x2000> held{};
    const auto real = [](std::uint32_t at) { return at < 0x1000 ? 0xE000 + at : 0xD000 + at - 0x1000; };
    for (std::uint32_t at = 0; at < held.size(); at += 4) {
        const std::uint32_t word = 0x9E3779B9u * (at + 1);
        rig.load(real(at), {word});
        for (unsigned i = 0; i < 4; i++)
            held[at + i] = static_cast<std::uint8_t>(word >> (8 * i));
    }
    rig.load(0, {
                    movw(0, 0x4000),
                    mcr(15, 0, 0, 2, 0, 0),  // 00: TTBR0
                    mov_imm(0, 1),
                    mcr(15, 0, 0, 3, 0, 0),  // 08: DACR
                    movt(0, 0x2000),
                    mcr(15, 0, 0, 1, 0, 0),  // 10: SCTLR: AFE and M
                    b(0x18, 0x40),
                });
    rig.load(0x40, {
                       ldr(4, 13, 0),  // 40
                       0xE1DD50B0,     // 44: ldrh r5, [sp]
                       str(6, 13, 8),  // 48
                       0xE1CD71B0,     // 4C: strh r7, [sp, #16]
                       ldr(8, 13, 8),  // 50
                       0xE1DD91B0,     // 54: ldrh r9, [sp, #16]
                       b(0x58, 0x40),  // 58
                   });
    CHECK(rig.core.run(7).cycles == 7 && rig.core.pc() == 0x40);
    std::uint32_t value = 0x12345678;
    for (std::uint32_t at = 0xFE0; at < 0x1010; at++) {
        const auto word = [&](std::uint32_t from) {
            return held[from] | held[from + 1] << 8 | held[from + 2] << 16 |
                   static_cast<std::uint32_t>(held[from + 3]) << 24;
        };
        value = value * 1664525 + 1013904223;
        rig.core.set_reg(13, 0x00100000 + at);
        rig.core.set_reg(6, value);
        rig.core.set_reg(7, ~value);
        CHECK(rig.core.run(7).cycles == 7 && rig.core.pc() == 0x40 && !rig.diag.stopped());
        CHECK(rig.core.reg(4) == word(at) && rig.core.reg(5) == (word(at) & 0xFFFF));
        for (unsigned i = 0; i < 4; i++)
            held[at + 8 + i] = static_cast<std::uint8_t>(value >> (8 * i));
        for (unsigned i = 0; i < 2; i++)
            held[at + 16 + i] = static_cast<std::uint8_t>(~value >> (8 * i));
        CHECK(rig.core.reg(8) == value && rig.core.reg(9) == (~value & 0xFFFF));
    }
    for (std::uint32_t at = 0; at < held.size(); at += 4) {
        CHECK(rig.mem32(real(at)) ==
              (held[at] | held[at + 1] << 8 | held[at + 2] << 16 | static_cast<std::uint32_t>(held[at + 3]) << 24));
    }
}

// What the memory is, as the operations that translate an address say it in PAR.
TEST(arm_mmu_translation_tells_memory) {
    struct Kind {
        std::uint32_t tex, c, b, s, says;  // `says`: bit 7 shared, 4-6 the inner cache, 2 and 3 the outer one
    };
    constexpr std::array<Kind, 8> kKinds = {{
        {1, 1, 1, 1, 0xD4},  // kept in both, and a line for what is written too
        {1, 1, 1, 0, 0x54},
        {4, 0, 1, 1, 0xD0},  // in the first alone
        {1, 0, 0, 0, 0x00},  // in none
        {0, 1, 0, 0, 0x68},  // written through
        {0, 1, 1, 0, 0x7C},  // written back, but no line for what is written
        {0, 0, 1, 1, 0xB0},  // a device
        {0, 0, 0, 1, 0x90},  // strongly ordered
    }};
    Rig rig;
    rig.load(0x4000, {0x00000C02});  // the program's own section
    for (std::uint32_t n = 0; n < kKinds.size(); n++) {
        const auto& [tex, c, b, s, says] = kKinds[n];
        const std::uint32_t cached = c << 3 | b << 2;
        rig.load(0x4004 + 4 * n, {(n + 1) << 20 | s << 16 | tex << 12 | 0xC02 | cached});  // a section
        rig.load(0x5000 + 4 * n, {0x7000 | s << 10 | tex << 6 | 0x32 | cached});           // a small page
        for (std::uint32_t i = 0; i < 16; i++)                                             // a large one
            rig.load(0x5040 + 64 * n + 4 * i, {0x10000 | tex << 12 | s << 10 | 0x31 | cached});
    }
    rig.load(0x4000 + 4 * 0x40, {0x5001});  // the pages
    rig.load(0x100, {
                        movw(0, 0x4000),         // 100: movw r0, #0x4000
                        mcr(15, 0, 0, 2, 0, 0),  // 104: mcr p15, 0, r0, c2, c0, 0   (TTBR0)
                        mov_imm(0, 1),           // 108: mov r0, #1
                        mcr(15, 0, 0, 3, 0, 0),  // 10C: mcr p15, 0, r0, c3, c0, 0   (DACR: domain 0 is a client)
                        mrc(15, 0, 0, 1, 0, 0),  // 110: mrc p15, 0, r0, c1, c0, 0
                        orr_imm(0, 0, 1),        // 114: orr r0, r0, #1              (M)
                        mcr(15, 0, 0, 1, 0, 0),  // 118: mcr p15, 0, r0, c1, c0, 0   (SCTLR)
                        mcr(15, 0, 1, 7, 8, 0),  // 11C: mcr p15, 0, r1, c7, c8, 0   (ATS1CPR)
                        mrc(15, 0, 8, 7, 4, 0),  // 120: mrc p15, 0, r8, c7, c4, 0   (PAR)
                    });
    rig.core.set_reg(15, 0x100);
    CHECK(rig.core.run(7).cycles == 7);
    const auto translated = [&](std::uint32_t address) {
        rig.core.set_reg(1, address);
        rig.core.set_reg(15, 0x11C);
        CHECK(rig.core.run(2).cycles == 2 && !rig.diag.stopped());
        return rig.core.reg(8) & 0xFFFFF0FF;
    };
    for (std::uint32_t n = 0; n < kKinds.size(); n++) {
        CHECK(translated((n + 1) << 20 | 0x123) == ((n + 1) << 20 | kKinds[n].says));
        CHECK(translated(0x0400'0123 + (n << 12)) == (0x7000 | kKinds[n].says));
        CHECK(translated(0x0401'4123 + (n << 16)) == (0x1'4000 | kKinds[n].says));
    }
    CHECK(translated(0x0500'0000) & 1);
}

TEST(arm_mmu_short_descriptors) {
    Rig rig;
    // TTBR0's table at 0x4000: with TTBCR.N = 2 it covers the first gigabyte (1024 entries).
    rig.load(0x4000, {0x00000402,    // 0x000xxxxx -> 0x000xxxxx: section, domain 0, PL1 read/write, accessed
                      0x00005021});  // 0x001xxxxx: page table at 0x5000, domain 1
    rig.load(0x500C, {0x00006012});  // 0x00103xxx -> 0x00006xxx: small page, PL1 read/write, accessed
    // TTBR1's table at 0x8000 (16 KiB): everything from 0x40000000 up.
    rig.load(0xA000, {0x00000422});  // 0x800xxxxx -> 0x000xxxxx: section, domain 1
    rig.load(0xA400, {0xE0000402});  // 0x900xxxxx -> 0xE00xxxxx: section, domain 0 (the test device)
    rig.load(0x6004, {0x600D600D});
    rig.load(0xC000, {0xC0DEC0DE});
    rig.load(0, {
                    b(0, 0x100),     // 000: b 0x100
                    b(4, 4),         // 004: b .
                    b(8, 8),         // 008: b .
                    b(0xC, 0xC),     // 00C: b .
                    b(0x10, 0x300),  // 010: b 0x300   (data abort)
                });
    rig.load(0x100, {
                        movw(0, 0x4000),         // 100: movw r0, #0x4000
                        mcr(15, 0, 0, 2, 0, 0),  // 104: mcr p15, 0, r0, c2, c0, 0   (TTBR0)
                        movw(0, 0x8000),         // 108: movw r0, #0x8000
                        mcr(15, 0, 0, 2, 0, 1),  // 10C: mcr p15, 0, r0, c2, c0, 1   (TTBR1)
                        mov_imm(0, 2),           // 110: mov r0, #2
                        mcr(15, 0, 0, 2, 0, 2),  // 114: mcr p15, 0, r0, c2, c0, 2   (TTBCR.N = 2)
                        mov_imm(0, 5),           // 118: mov r0, #5
                        mcr(15, 0, 0, 3, 0, 0),  // 11C: mcr p15, 0, r0, c3, c0, 0   (DACR: domains 0 and 1 are clients)
                        mrc(15, 0, 0, 1, 0, 0),  // 120: mrc p15, 0, r0, c1, c0, 0
                        orr_imm(0, 0, 1),        // 124: orr r0, r0, #1              (M)
                        orr_imm(0, 0, 0x202),    // 128: orr r0, r0, #0x20000000     (AFE)
                        mcr(15, 0, 0, 1, 0, 0),  // 12C: mcr p15, 0, r0, c1, c0, 0   (SCTLR)
                        movw(1, 0xC000),         // 130: movw r1, #0xC000
                        movt(1, 0x8000),         // 134: movt r1, #0x8000
                        ldr(2, 1, 0),            // 138: ldr r2, [r1]        (0x8000C000: section through TTBR1)
                        movw(1, 0x3004),         // 13C: movw r1, #0x3004
                        movt(1, 0x0010),         // 140: movt r1, #0x0010
                        ldr(3, 1, 0),            // 144: ldr r3, [r1]        (0x00103004: small page through TTBR0)
                        mcr(15, 0, 1, 7, 8, 0),  // 148: mcr p15, 0, r1, c7, c8, 0   (ATS1CPR)
                        mrc(15, 0, 8, 7, 4, 0),  // 14C: mrc p15, 0, r8, c7, c4, 0   (PAR)
                        movw(1, 0x0000),         // 150: movw r1, #0
                        movt(1, 0x9000),         // 154: movt r1, #0x9000
                        ldrb(4, 1, 0x21),        // 158: ldrb r4, [r1, #0x21]   (the device, at a virtual address)
                        movw(1, 0x0010),         // 15C: movw r1, #0x0010
                        movt(1, 0x0020),         // 160: movt r1, #0x0020
                        ldr(9, 1, 0),            // 164: ldr r9, [r1]        (0x00200010: not mapped)
                        mov_imm(10, 0xAA),       // 168: mov r10, #0xAA
                        b(0x16C, 0x16C),         // 16C: b .
                    });
    rig.load(0x300, {
                        mrc(15, 0, 5, 5, 0, 0),  // 300: mrc p15, 0, r5, c5, c0, 0   (DFSR)
                        mrc(15, 0, 6, 6, 0, 0),  // 304: mrc p15, 0, r6, c6, c0, 0   (DFAR)
                        mov_imm(7, 0x77),        // 308: mov r7, #0x77
                        kSubsPcLr4,              // 30C: subs pc, lr, #4   (to the instruction after the load)
                    });
    RunResult r = rig.core.run(13);  // the MMU is on, and the code still runs where it was
    CHECK(r.cycles == 13 && r.reason == StopReason::Budget && rig.core.pc() == 0x130);
    CHECK((rig.cp15(0, 1, 0, 0) & 0x20000001) == 0x20000001 && rig.cp15(0, 2, 0, 2) == 2);
    r = rig.core.run(13);
    CHECK(r.cycles == 13 && rig.core.pc() == 0x164 && !rig.diag.stopped());
    CHECK(rig.core.reg(2) == 0xC0DEC0DE);
    CHECK(rig.core.reg(3) == 0x600D600D);
    CHECK((rig.core.reg(8) & 0xFFFFF001) == 0x00006000);  // PAR: the page's physical address, no fault
    // The device sees its own offset, and the bus the physical address.
    CHECK(rig.core.reg(4) == 0x5A && rig.recorder.seen.size() == 1);
    CHECK((rig.recorder.seen[0] == Call{0x158, kDevice + 0x21, 1, false, 0x5A}));
    // A translation fault is the guest's: a data abort, with the fault status and address.
    r = rig.core.run(1);
    CHECK(r.cycles == 1 && rig.core.pc() == 0x10 && rig.mode() == kAbt && rig.core.reg(14) == 0x16C);
    CHECK(rig.traced("data abort at 00000164, address 00200010"));
    r = rig.core.run(7);
    CHECK(r.cycles == 7 && rig.core.pc() == 0x16C && rig.mode() == kSvcMode && !rig.diag.stopped());
    CHECK((rig.core.reg(5) & 0x40F) == 0x005);  // translation fault, first level
    CHECK(rig.core.reg(6) == 0x00200010 && rig.core.reg(7) == 0x77 && rig.core.reg(9) == 0 && rig.core.reg(10) == 0xAA);
}

// Every core knows which one it is: MPIDR's low bits, with the multiprocessing bit set.
TEST(arm_core_number) {
    for (unsigned index = 0; index < 4; index++) {
        Rig rig(index);
        rig.load(0, {
                        mrc(15, 0, 0, 0, 0, 5),  // 0: mrc p15, 0, r0, c0, c0, 5   (MPIDR)
                        b(4, 4),                 // 4: b .
                    });
        CHECK(rig.core.run(1).cycles == 1 && rig.core.reg(0) == (0x80000000u | index));
        rig.core.reset();
        CHECK(rig.core.reg(0) == 0);
        CHECK(rig.core.run(1).cycles == 1 && rig.core.reg(0) == (0x80000000u | index));
        CHECK(rig.cp15(0, 0, 0, 5) == (0x80000000u | index));
    }
}

// The MMU goes on in code that the new tables do not map: what the core has fetched by then
// runs, up to the branch that leaves it. The kernel wakes up so. Not after a barrier, and not
// for whoever comes back.
TEST(arm_mmu_on_unmapped) {
    enum { Straight, Barrier };
    for (const int kind : {Straight, Barrier}) {
        for (const std::uint64_t slice : {1u, 3u, 100u}) {
            Rig rig;
            rig.load(0xA000,
                     {0x00000402});  // 0x800xxxxx -> 0x000xxxxx: section, PL1 read/write, accessed; nothing else
            rig.load(0, {b(0, 0x100)});
            rig.load(0xC, {b(0xC, 0x200)});  // prefetch abort, through VBAR
            rig.load(0x100, {
                                movw(0, 0x8000),                               // 100
                                mcr(15, 0, 0, 2, 0, 0),                        // 104: TTBR0
                                mov_imm(0, 1),                                 // 108
                                mcr(15, 0, 0, 3, 0, 0),                        // 10C: DACR
                                movt(1, 0x8000),                               // 110
                                mcr(15, 0, 1, 12, 0, 0),                       // 114: VBAR = 0x80000000
                                movt(0, 0x2000),                               // 118: AFE and M
                                mcr(15, 0, 0, 1, 0, 0),                        // 11C: SCTLR
                                kind == Barrier ? 0xF57FF06F : mov_imm(4, 7),  // 120: isb
                                mcr(15, 0, 4, 7, 5, 0),                        // 124: ICIALLU
                                movw(2, 0x0300),                               // 128
                                movt(2, 0x8000),                               // 12C
                                0xE12FFF12,                                    // 130: bx r2
                            });
            rig.load(0x200, {mrc(15, 0, 6, 6, 0, 2), b(0x204, 0x204)});     // IFAR
            rig.load(0x300, {mov_imm(5, 9), movw(2, 0x0124), 0xE12FFF12});  // back to where the MMU went on
            for (std::uint64_t ran = 0; ran < 40; ran += slice)
                CHECK(rig.core.run(slice).reason == StopReason::Budget);
            CHECK(!rig.diag.stopped() && rig.core.pc() == 0x80000204);
            CHECK(rig.core.reg(4) == (kind == Barrier ? 0u : 7u) && rig.core.reg(5) == (kind == Barrier ? 0u : 9u) &&
                  rig.core.reg(6) == 0x124);
        }
    }
}

// A global section the core has used stays in its TLB when TTBR0 goes to tables that do not
// have it, until an invalidation that means it. The kernel wakes up through such a one.
TEST(arm_section_outlives_its_table) {
    const std::uint32_t nothing = 0xE320F000;
    struct Case {
        std::uint32_t between, section;
        bool used, kept;
    };
    const Case cases[] = {
        {nothing, 0x00000402, true, true},
        {nothing, 0x00000402, false, false},                // never looked up
        {nothing, 0x00020402, true, false},                 // it belongs to an address space
        {mcr(15, 0, 0, 1, 0, 0), 0x00000402, true, true},   // SCTLR again, with A off as it was
        {mcr(15, 0, 3, 8, 7, 0), 0x00000402, true, false},  // TLBIALL
        {mcr(15, 0, 3, 8, 3, 0), 0x00000402, true, false},  // TLBIALLIS
        {mcr(15, 0, 1, 8, 7, 1), 0x00000402, true, false},  // TLBIMVA, this address
        {mcr(15, 0, 3, 8, 7, 1), 0x00000402, true, true},   // TLBIMVA, another
        {mcr(15, 0, 1, 8, 7, 3), 0x00000402, true, false},  // TLBIMVAA
        {mcr(15, 0, 3, 8, 7, 2), 0x00000402, true, true},   // TLBIASID leaves what is global
    };
    int n = 0;
    for (const Case& c : cases) {
        Rig rig;
        rig.load(0x4000, {0x00000402});  // both tables: 0x000xxxxx -> 0x000xxxxx
        rig.load(0x8000, {0x00000402});
        rig.load(0x47C0, {c.section});  // the first: 0x1F0xxxxx -> 0x000xxxxx too
        rig.load(0xC000, {0x600D600D});
        rig.load(0, {b(0, 0x100)});
        rig.load(0x10, {b(0x10, 0x300)});  // data abort
        rig.load(0x100, {
                            movw(0, 0x4000),
                            mcr(15, 0, 0, 2, 0, 0),  // TTBR0
                            mov_imm(0, 1),
                            mcr(15, 0, 0, 3, 0, 0),  // DACR
                            movt(0, 0x2000),
                            mcr(15, 0, 0, 1, 0, 0),  // SCTLR: AFE and M
                            movw(1, 0xC000),
                            movt(1, 0x1F00),
                            mov_imm(3, 0),
                            c.used ? ldr(4, 1, 0) : nothing,
                            movw(2, 0x8000),
                            mcr(15, 0, 2, 2, 0, 0),  // the other tables
                            c.between,
                            ldr(5, 1, 0),
                            b(0x138, 0x138),
                        });
        rig.load(0x300, {mov_imm(6, 1), b(0x304, 0x304)});
        rig.core.run(40);
        n++;
        if (rig.core.reg(5) != (c.kept ? 0x600D600Du : 0u) || rig.core.reg(6) != (c.kept ? 0u : 1u)) {
            throw TestFailure("case " + std::to_string(n) +
                              (c.kept ? ": the section is gone" : ": the section is still there"));
        }
    }
}

// SCTLR has bits a Cortex-A9 always reads as one, whatever is written, in both worlds.
TEST(arm_sctlr_fixed_bits) {
    Rig rig;
    rig.load(0, {
                    mov_imm(0, 0),           // 00: mov r0, #0
                    mcr(15, 0, 0, 1, 0, 0),  // 04: mcr p15, 0, r0, c1, c0, 0   (SCTLR)
                    mrc(15, 0, 1, 1, 0, 0),  // 08: mrc p15, 0, r1, c1, c0, 0
                    0xF1020016u,             // 0C: cps #0x16                   (Monitor mode)
                    mov_imm(2, 1),           // 10: mov r2, #1
                    mcr(15, 0, 2, 1, 1, 0),  // 14: mcr p15, 0, r2, c1, c1, 0   (SCR.NS: the other world's registers)
                    mcr(15, 0, 0, 1, 0, 0),  // 18: mcr p15, 0, r0, c1, c0, 0   (the non-secure SCTLR)
                    mrc(15, 0, 3, 1, 0, 0),  // 1C: mrc p15, 0, r3, c1, c0, 0
                    b(0x20, 0x20),           // 20: b .
                });
    RunResult r = rig.core.run(3);
    CHECK(r.cycles == 3 && rig.core.reg(1) == 0x00C50078 && rig.cp15(0, 1, 0, 0) == 0x00C50078);
    r = rig.core.run(6);
    CHECK(r.cycles == 6 && rig.mode() == kMon && rig.core.pc() == 0x20);
    CHECK(rig.core.reg(3) == 0x00C50078 && rig.cp15(0, 1, 0, 0, false) == 0x00C50078);

    // What SKBL writes last. It turns the MMU on, so it is looked at from outside.
    Rig on;
    on.load(0, {
                   movw(0, 0x5805),         // 0: movw r0, #0x5805
                   movt(0, 0x2000),         // 4: movt r0, #0x2000
                   mcr(15, 0, 0, 1, 0, 0),  // 8: mcr p15, 0, r0, c1, c0, 0
               });
    CHECK(on.core.run(3).cycles == 3 && on.cp15(0, 1, 0, 0) == 0x20C5587D);
}

// A 64 KiB page is one page from end to end, also for a guest that wrote SCTLR without
// the bits that always read as one (bit 23 among them, which chose the table format
// before ARMv6: four parts with permissions of their own).
TEST(arm_mmu_large_page) {
    Rig rig;
    rig.load(0x8000, {0x00000402,    // 0x000xxxxx -> 0x000xxxxx: section, PL1 read/write, accessed
                      0x0000C001});  // 0x001xxxxx: page table at 0xC000
    for (std::uint32_t at = 0xC000; at < 0xC040; at += 4)
        rig.load(at, {0x0000941D});  // 0x0010xxxx -> 0x0000xxxx: large page, PL1 read/write, accessed, no execute
    rig.load(0, {
                    b(0, 0x100),    // 000: b 0x100
                    b(4, 4),        // 004: b .
                    b(8, 8),        // 008: b .
                    b(0xC, 0xC),    // 00C: b .
                    b(0x10, 0x10),  // 010: b .   (data abort)
                });
    rig.load(0x100, {
                        movw(0, 0x8000),         // 100: movw r0, #0x8000
                        mcr(15, 0, 0, 2, 0, 0),  // 104: mcr p15, 0, r0, c2, c0, 0   (TTBR0)
                        mov_imm(0, 1),           // 108: mov r0, #1
                        mcr(15, 0, 0, 3, 0, 0),  // 10C: mcr p15, 0, r0, c3, c0, 0   (DACR: domain 0 is a client)
                        movt(0, 0x2000),         // 110: movt r0, #0x2000            (AFE and M, nothing else)
                        mcr(15, 0, 0, 1, 0, 0),  // 114: mcr p15, 0, r0, c1, c0, 0   (SCTLR)
                        movw(1, 0x0200),         // 118: movw r1, #0x0200
                        movt(1, 0x0010),         // 11C: movt r1, #0x0010
                        str(0, 1, 0),            // 120: str r0, [r1]                (0x00100200)
                        movw(1, 0x3FFC),         // 124: movw r1, #0x3FFC
                        movt(1, 0x0010),         // 128: movt r1, #0x0010
                        str(0, 1, 0),            // 12C: str r0, [r1]
                        str(0, 1, 4),            // 130: str r0, [r1, #4]            (0x00104000)
                        movw(1, 0xFFFC),         // 134: movw r1, #0xFFFC
                        movt(1, 0x0010),         // 138: movt r1, #0x0010
                        str(0, 1, 0),            // 13C: str r0, [r1]
                        b(0x140, 0x140),         // 140: b .
                    });
    const RunResult r = rig.core.run(17);
    if (rig.traced("exception"))
        throw TestFailure(rig.trace.front());
    CHECK(r.cycles == 17 && rig.core.pc() == 0x140 && rig.mode() == kSvcMode && !rig.diag.stopped());
    for (std::uint32_t at : {0x200u, 0x3FFCu, 0x4000u, 0xFFFCu})
        CHECK(rig.mem32(at) == 0x20000001);
}

// The preload engine is there and has nothing to do: its queue can be emptied, and it
// says it is not running. The rest of it is not modelled.
TEST(arm_preload_engine_idle) {
    Rig rig;
    rig.load(0, {
                    mov_imm(1, 0x5A),         // 00: mov r1, #0x5A
                    mcr(15, 0, 1, 11, 2, 1),  // 04: mcr p15, 0, r1, c11, c2, 1   (FIFO flush)
                    mrc(15, 0, 1, 11, 0, 2),  // 08: mrc p15, 0, r1, c11, c0, 2   (activity status)
                    mcr(15, 0, 1, 11, 3, 0),  // 0C: pause, resume, kill
                    mcr(15, 0, 1, 11, 3, 1),
                    mcr(15, 0, 1, 11, 3, 2),
                    mrc(15, 0, 2, 11, 0, 0),  // 18: ID
                    mrc(15, 0, 3, 11, 0, 4),  // 1C: FIFO status
                    0xE3E04000u,              // 20: mvn r4, #0
                    mcr(15, 0, 4, 11, 1, 1),  // 24: parameters control
                    mrc(15, 0, 5, 11, 1, 1),
                    b(0x2C, 0x2C),
                });
    const RunResult r = rig.core.run(12);
    CHECK(r.cycles == 12 && r.reason == StopReason::Budget && rig.core.reg(1) == 0 && !rig.diag.stopped() &&
          rig.core.pc() == 0x2C);
    CHECK(rig.core.reg(2) == 0x0010'0001 && rig.core.reg(3) == 16 && rig.core.reg(5) == 0x3FFF'FFFF);

    // Not for the non-secure world without NSACR.PLE, nor for user mode without PLEUAR; the status is for all.
    for (const bool world : {false, true}) {
        for (const bool allowed : {false, true}) {
            Rig who;
            who.load(0, {b(0, 0x100), b(4, 4)});
            who.load(0x100, {mov_imm(0, allowed && world ? 0x801 : 0), mcr(15, 0, 0, 1, 1, 2), mov_imm(0, allowed),
                             mcr(15, 0, 0, 11, 1, 0), mov_imm(0, world ? 0x31 : 0x30), 0xF1020016u,
                             mcr(15, 0, 0, 1, 1, 0), world ? 0xF1020013u : 0xF1020010u, mrc(15, 0, 6, 11, 0, 2),
                             mcr(15, 0, 0, 11, 2, 1), b(0x128, 0x128)});
            who.core.set_reg(6, 0x66);
            who.core.run(13);
            CHECK(!who.diag.stopped() && who.core.reg(6) == 0 && who.core.pc() == (allowed ? 0x128u : 4u));
        }
    }
}

// Which Jazelle the core has. User mode may ask as long as the kernel lets it (JOSCR.CD).
TEST(arm_jazelle_identity) {
    for (const std::uint32_t closed : {0u, 2u}) {
        Rig rig;
        rig.load(0, {b(0, 0x100), b(4, 4)});
        rig.load(0x100, {mrc(14, 7, 5, 0, 0, 0), mov_imm(0, closed), mcr(14, 7, 0, 1, 0, 0), 0xF1020010u,
                         mrc(14, 7, 6, 0, 0, 0), b(0x114, 0x114)});
        rig.core.run(10);
        CHECK(!rig.diag.stopped() && rig.core.reg(5) == 0xF410'0168);
        CHECK(closed ? rig.core.pc() == 4 && rig.core.reg(6) == 0
                     : rig.core.pc() == 0x114 && rig.core.reg(6) == 0xF410'0168);
    }
}

// The second register that programs a channel.
constexpr std::uint32_t preload_shape(unsigned words, unsigned stride, unsigned blocks) {
    return (words - 1) << 18 | stride << 10 | (blocks - 1) << 2;
}

// A channel at work: a line every ten clocks here, and an instruction takes one.
TEST(arm_preload_engine_works) {
    constexpr std::uint32_t kNew = 0xEC410F0Bu;  // mcrr p15, 0, r0, r1, c11
    const auto status = [](unsigned rt) { return mrc(15, 0, rt, 11, 0, 2); };
    const auto places = [](unsigned rt) { return mrc(15, 0, rt, 11, 0, 4); };
    Rig rig;
    rig.load(0, {
                    mcr(15, 0, 2, 11, 1, 1),  // 00: limits, and nine clocks between two lines
                    kNew,                     // 04: four blocks of a line
                    status(3),
                    places(4),  // 08: works on it; the place it had is free
                    kNew,
                    places(5),  // 10: a second one waits
                    b(0x18, 0x18),
                });
    rig.core.set_reg(0, 0x1000);
    rig.core.set_reg(1, preload_shape(8, 0, 4));
    rig.core.set_reg(2, 0x3FFF'FF09);
    rig.core.run(7);
    CHECK(!rig.diag.stopped() && rig.core.reg(3) == 1 && rig.core.reg(4) == 16 && rig.core.reg(5) == 15);
    const auto now = [&] { return std::pair(rig.cp15(0, 11, 0, 2), rig.cp15(0, 11, 0, 4)); };
    rig.core.run(24);  // the fourth line is asked for 30 clocks after the first, and the next channel begins
    CHECK(now() == std::pair(1u, 15u));
    rig.core.run(10);
    CHECK(now() == std::pair(1u, 16u));
    rig.core.run(40);
    CHECK(now() == std::pair(0u, 16u));

    // The limits are masks: one block of one word is left of the same.
    Rig limited;
    limited.load(0, {mcr(15, 0, 2, 11, 1, 1), kNew, b(8, 8)});
    limited.core.set_reg(0, 0x1000);
    limited.core.set_reg(1, preload_shape(8, 0, 4));
    limited.core.set_reg(2, 0x0000'0009);
    limited.core.run(3);
    CHECK(!limited.diag.stopped() && limited.cp15(0, 11, 0, 2) == 0);

    // A line in each clock without that.
    Rig fast;
    fast.load(
        0, {movw(2, 0), 0xE34F'2FFFu /* movt r2, #0xFFFF */, mcr(15, 0, 2, 11, 1, 1), kNew, status(3), b(0x14, 0x14)});
    fast.core.set_reg(0, 0x1000);
    fast.core.set_reg(1, preload_shape(8 * 20, 0, 1));
    fast.core.run(5);
    CHECK(fast.core.reg(3) == 1);
    fast.core.run(10);
    CHECK(fast.cp15(0, 11, 0, 2) == 1);
    fast.core.run(20);
    CHECK(fast.cp15(0, 11, 0, 2) == 0);

    // Paused, as many as there are places are kept; a flush forgets them, and what comes after it waits as well.
    Rig paused;
    paused.load(0, {mcr(15, 0, 2, 11, 1, 1), mcr(15, 0, 0, 11, 3, 0), b(8, 0x100)});
    for (unsigned n = 0; n < 17; n++)
        paused.load(0x100 + 4 * n, {kNew});
    paused.load(0x144, {
                           status(3),
                           places(4),                // 144
                           mcr(15, 0, 0, 11, 2, 1),  // 14C: flush
                           places(5),
                           kNew,
                           places(6),                // 150
                           mcr(15, 0, 0, 11, 3, 1),  // 15C: resume
                           status(7),                // 160
                           mcr(15, 0, 0, 11, 3, 2),  // 164: kill
                           status(8),
                           b(0x16C, 0x16C),
                       });
    paused.core.set_reg(0, 0x1000);
    paused.core.set_reg(1, preload_shape(8, 0, 4));
    paused.core.set_reg(2, 0x3FFF'FF09);
    paused.core.run(3 + 17 + 11);
    CHECK(!paused.diag.stopped() && paused.core.pc() == 0x16C);
    CHECK(paused.core.reg(3) == 0 && paused.core.reg(4) == 0 && paused.core.reg(5) == 16 && paused.core.reg(6) == 15);
    CHECK(paused.core.reg(7) == 1 && paused.core.reg(8) == 0);

    // The event counters: lines asked for, channels done and programmed.
    const auto count = [&](std::uint32_t event) {
        Rig c;
        c.load(0, {mcr(15, 0, 2, 11, 1, 1), mov_imm(3, event), mcr(15, 0, 3, 9, 13, 1), mov_imm(3, 1),
                   mcr(15, 0, 3, 9, 12, 1), mcr(15, 0, 3, 9, 12, 0), kNew, kNew, b(0x20, 0x20)});
        c.core.set_reg(0, 0x1000);
        c.core.set_reg(1, preload_shape(8, 0, 4));
        c.core.set_reg(2, 0x3FFF'FF00);
        c.core.run(100);
        return c.cp15(0, 9, 13, 2);
    };
    CHECK(count(0xA0) == 8 && count(0xA1) == 0 && count(0xA2) == 0 && count(0xA3) == 2 && count(0xA4) == 0 &&
          count(0xA5) == 2);

    // A change of address translations empties it: all of them, or those of an address space.
    const auto after = [&](std::uint32_t instruction, std::uint32_t value) {
        Rig c;
        c.load(0, {mcr(15, 0, 2, 11, 1, 1), mcr(15, 0, 4, 13, 0, 1), mcr(15, 0, 0, 11, 3, 0), kNew, instruction,
                   places(6), b(0x18, 0x18)});
        c.core.set_reg(0, 0x1000);
        c.core.set_reg(1, preload_shape(8, 0, 4));
        c.core.set_reg(2, 0x3FFF'FF00);
        c.core.set_reg(4, 5);  // the address space
        c.core.set_reg(5, value);
        c.core.run(7);
        CHECK(!c.diag.stopped());
        return c.core.reg(6);
    };
    CHECK(after(mcr(15, 0, 5, 8, 7, 0), 0) == 16 &&
          after(mcr(15, 0, 5, 8, 3, 0), 0) == 16);  // TLBIALL, and for all cores
    CHECK(after(mcr(15, 0, 5, 8, 7, 2), 5) == 16 && after(mcr(15, 0, 5, 8, 7, 2), 6) == 15);            // TLBIASID
    CHECK(after(mcr(15, 0, 5, 8, 3, 1), 0x9005) == 16 && after(mcr(15, 0, 5, 8, 7, 1), 0x9006) == 15);  // TLBIMVA
    CHECK(after(mcr(15, 0, 5, 8, 7, 3), 0x9006) == 16);                                                 // TLBIMVAA
    CHECK(after(mcr(15, 0, 5, 3, 0, 0), 1) == 16 && after(mcr(15, 0, 5, 10, 2, 0), 0) == 16 &&
          after(mcr(15, 0, 5, 10, 2, 1), 0) == 16);  // DACR, PRRR, NMRR
    CHECK(after(mcr(15, 0, 5, 7, 5, 0), 0) == 15);   // ICIALLU: not one
}

TEST(arm_preload_lines) {
    using Lines = std::vector<std::uint32_t>;
    const auto flat = [](std::uint32_t address) { return std::optional<Addr>(address & ~0xFFFu); };
    const auto of = [&](std::uint32_t address, std::uint32_t shape) { return ArmPreload::lines(address, shape, flat); };
    CHECK((of(0x1000, preload_shape(1, 0, 1)) == Lines{0x80}));
    CHECK((of(0x1000, preload_shape(8, 0, 3)) == Lines{0x80, 0x81, 0x82}));
    // A block that does not begin with a line has a part of one more; the next begins behind it, in that one.
    CHECK((of(0x1010, preload_shape(8, 0, 2)) == Lines{0x80, 0x81, 0x81, 0x82}));
    CHECK((of(0x1000, preload_shape(16, 0xFF, 2)) == Lines{0x80, 0x81, 0xA0, 0xA1}));
    CHECK((of(0x1000, preload_shape(1, 15, 3)) == Lines{0x80, 0x82, 0x84}));
    CHECK(of(0, preload_shape(0x4000, 0, 256)).size() == 16u * 1024 * 1024 / 32);
    // The two low bits of both registers are nothing, and addresses go round.
    CHECK(of(0x1003, preload_shape(8, 0, 1) | 3) == Lines{0x80});
    CHECK((of(0xFFFF'FFE0, preload_shape(16, 0, 1)) == Lines{0x07FF'FFFF, 0}));
    // By pages, each asked for once in a row; one that is not there has no lines.
    unsigned asked = 0;
    const Lines two = ArmPreload::lines(0x1FC0, preload_shape(32, 0, 1), [&](std::uint32_t address) {
        asked++;
        return address >> 12 == 1 ? std::optional<Addr>(0x4000'5000) : std::nullopt;
    });
    CHECK(asked == 2 && (two == Lines{0x0200'02FE, 0x0200'02FF, ArmPreload::kNone, ArmPreload::kNone}));
}

TEST(arm_preload_channels) {
    std::vector<std::pair<std::uint32_t, std::uint64_t>> asked;
    using Asked = decltype(asked);
    ArmPreload p;
    p.ask = [&](std::uint32_t line, std::uint64_t at) { asked.emplace_back(line, at); };
    p.set_pace(10, 0);
    p.program({1, 2, ArmPreload::kNone, 3}, 7, 100);
    CHECK(p.running() && p.places() == 16 && p.works());
    p.program({4}, 8, 105);
    p.settle(125);  // at 120 there was no address: nobody is told, and it takes its time
    CHECK((asked == Asked{{1, 100}, {2, 110}}) && p.counts().skipped == 1 && p.places() == 15);
    p.settle(1000);
    CHECK((asked == Asked{{1, 100}, {2, 110}, {3, 130}, {4, 140}}) && !p.running() && !p.has() &&
          p.counts().asked == 4 && p.counts().done == 2);

    // A pause stops the channel where it is; so many lines later it goes on.
    asked.clear();
    p.program({1, 2, 3}, 7, 2000);
    p.pause(2005);
    p.settle(3000);
    CHECK((asked == Asked{{1, 2000}}) && p.running() && !p.works());
    p.resume(3000);
    p.resume(3001);  // is not paused: nothing
    p.settle(3000 + 9);
    CHECK((asked == Asked{{1, 2000}, {2, 3000}}));
    p.settle(4000);
    CHECK((asked == Asked{{1, 2000}, {2, 3000}, {3, 3010}}));
    // Only the one at work is killed, and the next follows when its next line would have.
    asked.clear();
    p.program({5, 6}, 7, 4000);
    p.program({9}, 7, 4000);
    p.kill(4003);
    p.settle(5000);
    CHECK((asked == Asked{{5, 4000}, {9, 4010}}));

    // An address space's own, whether they work or wait.
    p.reset();
    p.set_pace(10, 0);
    for (const std::uint32_t space : {1u, 2u, 1u, 3u})
        p.program({space, space, space}, space, 0);
    p.forget(1, 5);
    CHECK(p.running() && p.places() == 15);
    p.forget(std::nullopt, 6);
    CHECK(!p.has() && p.counts().flushed == 0);
    // As many wait as have a place, and the rest is lost.
    p.pause(10);
    for (unsigned n = 0; n < 18; n++)
        p.program({n}, 0, 10);
    CHECK(p.places() == 0 && p.counts().refused == 2 && p.counts().programmed == 4 + 16);
    p.flush(11);
    CHECK(p.places() == 16 && !p.has() && p.counts().flushed == 1);
    p.program({1}, 0, 12);
    CHECK(!p.running() && p.places() == 15);  // still paused
}

TEST(arm_ldrex_strex) {
    Rig rig;
    rig.load(0x9000, {0x1234});
    rig.load(0, {
                    movw(1, 0x9000),   // 00: movw r1, #0x9000
                    mov_imm(0, 0x5A),  // 04: mov r0, #0x5A
                    0xE1912F9Fu,       // 08: ldrex r2, [r1]
                    0xE1813F90u,       // 0C: strex r3, r0, [r1]   (succeeds: r3 = 0)
                    0xE1914F9Fu,       // 10: ldrex r4, [r1]
                    0xF57FF01Fu,       // 14: clrex
                    mov_imm(0, 0xA5),  // 18: mov r0, #0xA5
                    0xE1815F90u,       // 1C: strex r5, r0, [r1]   (fails: r5 = 1, nothing stored)
                    b(0x20, 0x20),     // 20: b .
                });
    rig.core.set_reg(3, 7);
    rig.core.set_reg(5, 7);
    RunResult r = rig.core.run(4);
    CHECK(r.cycles == 4 && rig.core.reg(2) == 0x1234 && rig.core.reg(3) == 0 && rig.mem32(0x9000) == 0x5A);
    r = rig.core.run(5);
    CHECK(r.cycles == 5 && r.reason == StopReason::Budget && rig.core.pc() == 0x20);
    CHECK(rig.core.reg(4) == 0x5A && rig.core.reg(5) == 1 && rig.mem32(0x9000) == 0x5A);
    CHECK(rig.mode() == kSvcMode && !rig.diag.stopped());
}

// strex with one register for the data and the status: unpredictable by the architecture,
// and on the Cortex-A9 the data is stored first. The console's kernel has it.
TEST(arm_strex_same_register) {
    Rig rig;
    rig.load(0x9000, {0x1234});
    rig.load(0, {
                    movw(1, 0x9000),   // 00: movw r1, #0x9000
                    mov_imm(0, 0x5A),  // 04: mov r0, #0x5A
                    0xE1912F9Fu,       // 08: ldrex r2, [r1]
                    0xE1810F90u,       // 0C: strex r0, r0, [r1]   (succeeds: r0 = 0)
                    mov_imm(4, 0xA5),  // 10: mov r4, #0xA5
                    0xE1814F94u,       // 14: strex r4, r4, [r1]   (fails: r4 = 1)
                    b(0x18, 0x18),     // 18: b .
                });
    const RunResult r = rig.core.run(6);
    CHECK(r.cycles == 6 && rig.core.pc() == 0x18 && !rig.diag.stopped());
    CHECK(rig.core.reg(0) == 0 && rig.core.reg(4) == 1 && rig.mem32(0x9000) == 0x5A);
}

// The registers a boot loader writes that the architecture leaves to the processor,
// and the ID registers it reads. Each is written and read back in secure supervisor mode.
// The domain register answers at two more places, as the kernel's code for a sleep has it.
TEST(arm_domain_register_aliases) {
    Rig rig;
    rig.load(0, {
                    movw(0, 0x5555),
                    movt(0, 0x1545),
                    mcr(15, 0, 0, 3, 0, 1),  // written at one of them
                    mrc(15, 0, 1, 3, 0, 0),
                    mrc(15, 0, 2, 3, 0, 2),
                    movw(0, 0x0001),
                    mcr(15, 0, 0, 3, 0, 2),
                    mrc(15, 0, 3, 3, 0, 0),
                    b(0x20, 0x20),
                });
    CHECK(rig.core.run(8).reason == StopReason::Budget && !rig.diag.stopped());
    CHECK(rig.core.reg(1) == 0x1545'5555 && rig.core.reg(2) == 0x1545'5555 && rig.core.reg(3) == 1);
}

TEST(arm_impdef_registers) {
    struct Reg {
        const char* name;
        unsigned cp, opc1, crn, crm, opc2;
        std::uint32_t write, expect;
    };
    const Reg regs[] = {
        {"ACTLR", 15, 0, 1, 0, 1, 0x149, 0x149},
        {"diagnostic", 15, 0, 15, 0, 1, 0x00400140, 0x00400140},
        {"power control", 15, 0, 15, 0, 0, 0x300, 0x300},
        {"PLEUAR", 15, 0, 11, 1, 0, 1, 1},
        {"TEECR", 14, 6, 0, 0, 0, 1, 1},
        {"TEEHBR", 14, 6, 1, 0, 0, 0x9000, 0x9000},
        {"JOSCR", 14, 7, 1, 0, 0, 3, 3},
        {"PMCR", 15, 0, 9, 12, 0, 1, 0x41093001},  // E; the rest says what it is
        {"JMCR", 14, 7, 2, 0, 0, 1, 1},
        {"Jazelle parameters", 14, 7, 3, 0, 0, 0x12345, 0x12345},
        {"DBGWFAR", 14, 0, 0, 6, 0, 0x8000, 0x8000},
        {"NSACR", 15, 0, 1, 1, 2, 0x10C00, 0x10C00},
        {"CSSELR", 15, 2, 0, 0, 0, 1, 1},
    };
    std::string failed;
    for (const Reg& reg : regs) {
        Rig rig;
        rig.load(0, {
                        b(0, 0x100),  // 000: b 0x100
                        b(4, 4),      // 004: b .   (undefined instruction)
                    });
        rig.load(0x100, {
                            movw(0, reg.write & 0xFFFF),                           // 100: movw r0, #low
                            movt(0, reg.write >> 16),                              // 104: movt r0, #high
                            mcr(reg.cp, reg.opc1, 0, reg.crn, reg.crm, reg.opc2),  // 108: mcr ..., r0, ...
                            mrc(reg.cp, reg.opc1, 1, reg.crn, reg.crm, reg.opc2),  // 10C: mrc ..., r1, ...
                            b(0x110, 0x110),                                       // 110: b .
                        });
        const RunResult r = rig.core.run(5);
        std::string why;
        std::uint32_t seen = rig.core.reg(1);
        if (r.cycles != 5 || r.reason != StopReason::Budget || rig.diag.stopped()) {
            why = "the run stopped";
        } else if (rig.mode() != kSvcMode || rig.core.pc() != 0x110) {
            why = "undefined instruction";
        } else if (seen != reg.expect) {
            why = "reads back ";
        } else if (throws<std::logic_error>(
                       [&] { rig.core.sysreg(reg.cp, reg.opc1, reg.crn, reg.crm, reg.opc2, true); })) {
            why = "sysreg does not know it";
        } else {
            seen = rig.core.sysreg(reg.cp, reg.opc1, reg.crn, reg.crm, reg.opc2, true);
            if (seen != reg.expect)
                why = "sysreg gives ";
        }
        if (why.empty())
            continue;
        if (why.back() == ' ')
            why += std::format("{:08x}", seen);
        failed += std::string(failed.empty() ? "" : "; ") + reg.name + ": " + why;
    }
    if (!failed.empty())
        throw TestFailure("registers: " + failed);

    // The ID registers: the main ID, and the cache geometry behind CSSELR.
    Rig rig;
    rig.load(0, {
                    b(0, 0x100),  // 000: b 0x100
                    b(4, 4),      // 004: b .
                });
    rig.load(0x100, {
                        mrc(15, 0, 2, 0, 0, 0),  // 100: mrc p15, 0, r2, c0, c0, 0   (MIDR)
                        mov_imm(0, 0),           // 104: mov r0, #0
                        mcr(15, 2, 0, 0, 0, 0),  // 108: mcr p15, 2, r0, c0, c0, 0   (CSSELR: level 1 data)
                        mrc(15, 1, 3, 0, 0, 0),  // 10C: mrc p15, 1, r3, c0, c0, 0   (CCSIDR)
                        mov_imm(0, 1),           // 110: mov r0, #1
                        mcr(15, 2, 0, 0, 0, 0),  // 114: mcr p15, 2, r0, c0, c0, 0   (CSSELR: level 1 instruction)
                        mrc(15, 1, 4, 0, 0, 0),  // 118: mrc p15, 1, r4, c0, c0, 0   (CCSIDR)
                        mrc(15, 1, 5, 0, 0, 1),  // 11C: mrc p15, 1, r5, c0, c0, 1   (CLIDR)
                        b(0x120, 0x120),         // 120: b .
                    });
    const RunResult r = rig.core.run(10);
    CHECK(r.cycles == 10 && rig.core.pc() == 0x120 && rig.mode() == kSvcMode);
    CHECK(rig.core.reg(2) == 0x410FC090 && rig.cp15(0, 0, 0, 0) == 0x410FC090);  // stand-in 50
    const auto ways = [](std::uint32_t ccsidr) { return ((ccsidr >> 3) & 0x3FF) + 1; };
    const auto sets = [](std::uint32_t ccsidr) { return ((ccsidr >> 13) & 0x7FFF) + 1; };
    const auto line_bytes = [](std::uint32_t ccsidr) { return 16u << (ccsidr & 7); };
    CHECK(ways(rig.core.reg(3)) == 4 && sets(rig.core.reg(3)) == 256 && line_bytes(rig.core.reg(3)) == 32);
    CHECK(ways(rig.core.reg(4)) == 4 && sets(rig.core.reg(4)) == 256 && line_bytes(rig.core.reg(4)) == 32);
    CHECK((rig.core.reg(5) & 7) == 3);  // level 1 has separate instruction and data caches
}

// Cache, branch predictor and TLB maintenance, as start-up code does it: every set of
// every way of the level 1 data cache.
TEST(arm_cache_ops_accepted) {
    Rig rig;
    rig.load(0, {
                    b(0, 0x100),  // 000: b 0x100
                    b(4, 4),      // 004: b .   (undefined instruction)
                });
    rig.load(0x100, {
                        mcr(15, 0, 0, 7, 5, 0),   // 100: mcr p15, 0, r0, c7, c5, 0   (ICIALLU)
                        mcr(15, 0, 0, 7, 5, 6),   // 104: mcr p15, 0, r0, c7, c5, 6   (BPIALL)
                        mcr(15, 0, 0, 8, 7, 0),   // 108: mcr p15, 0, r0, c8, c7, 0   (TLBIALL)
                        mov_imm(2, 0),            // 10C: mov r2, #0                  (way)
                        mov_imm(3, 0),            // 110: mov r3, #0                  (set)
                        0xE1A00F02u,              // 114: mov r0, r2, lsl #30
                        0xE1800283u,              // 118: orr r0, r0, r3, lsl #5
                        mcr(15, 0, 0, 7, 6, 2),   // 11C: mcr p15, 0, r0, c7, c6, 2   (DCISW)
                        mcr(15, 0, 0, 7, 10, 2),  // 120: mcr p15, 0, r0, c7, c10, 2  (DCCSW)
                        mcr(15, 0, 0, 7, 14, 2),  // 124: mcr p15, 0, r0, c7, c14, 2  (DCCISW)
                        add_imm(3, 3, 1),         // 128: add r3, r3, #1
                        0xE3530C01u,              // 12C: cmp r3, #0x100
                        0x1AFFFFF7u,              // 130: bne 0x114
                        add_imm(2, 2, 1),         // 134: add r2, r2, #1
                        0xE3520004u,              // 138: cmp r2, #4
                        0x1AFFFFF3u,              // 13C: bne 0x110
                        mov_imm(9, 0x99),         // 140: mov r9, #0x99
                        b(0x144, 0x144),          // 144: b .
                    });
    // b; three operations and a mov; 4 x (mov + 256 x 8 + 3); mov
    const std::uint64_t count = 1 + 3 + 1 + 4 * (1 + 256 * 8 + 3) + 1;
    const RunResult r = rig.core.run(count);
    CHECK(r.cycles == count && r.reason == StopReason::Budget && !rig.diag.stopped());
    CHECK(rig.core.pc() == 0x144 && rig.mode() == kSvcMode && rig.core.reg(9) == 0x99);
    CHECK(rig.core.reg(2) == 4 && rig.core.reg(3) == 0x100 && rig.core.reg(0) == 0xC0001FE0);
}

constexpr std::uint32_t bl(std::uint32_t at, std::uint32_t to) { return b(at, to) | 0x01000000u; }
constexpr std::uint32_t kIciallu = mcr(15, 0, 1, 7, 5, 0), kIcialluis = mcr(15, 0, 1, 7, 1, 0);
constexpr std::uint32_t kIcimvau = mcr(15, 0, 1, 7, 5, 1);  // the address is in r1
constexpr std::uint32_t kNopArm = 0xE320F000u;

// A program that calls a routine at 0x9000, does one maintenance operation and calls it
// again. The routine is replaced between the two by the host, which the translator
// does not see. Returns what the second call gave: 1 the old routine, 2 the new one.
std::uint32_t second_call(std::uint32_t operation, std::uint32_t r1) {
    Rig rig;
    rig.load(0, {
                    bl(0, 0x9000),  // 0: bl 0x9000
                    operation,      // 4: the operation
                    bl(8, 0x9000),  // 8: bl 0x9000
                    b(0xC, 0xC),    // C: b .
                });
    rig.load(0x9000, {mov_imm(0, 1), bx(14)});
    rig.core.set_reg(1, r1);
    CHECK(rig.core.run(3).cycles == 3 && rig.core.reg(0) == 1 && rig.core.pc() == 4);
    rig.load(0x9000, {mov_imm(0, 2)});
    const RunResult r = rig.core.run(5);
    CHECK(r.cycles == 5 && r.reason == StopReason::Budget && rig.core.pc() == 0xC && !rig.diag.stopped());
    return rig.core.reg(0);
}

// Code changed behind the core's back is run once the guest invalidates it, and not before.
TEST(arm_code_dropped_on_invalidate) {
    CHECK(second_call(kNopArm, 0) == 1);  // without this the rest would show nothing
    CHECK(second_call(kIciallu, 0) == 2);
    CHECK(second_call(kIcialluis, 0) == 2);
    CHECK(second_call(kIcimvau, 0x9000) == 2);
    CHECK(second_call(kIcimvau, 0x9007) == 2);  // any address in the line
    CHECK(second_call(kIcimvau, 0xA000) == 1);  // another page
}

// An instruction that lies across the end of a page, changed in its second half only:
// everything that is invalidated is looked at in both pages.
TEST(arm_code_dropped_across_pages) {
    for (const std::uint32_t operation : {kNopArm, kIciallu}) {
        Rig rig;
        rig.load(0, {0xE59FF008, 0, operation, b(12, 12), 0x9FFD});        // ldr pc, [pc, #8]: into Thumb code
        rig.load(0x9FFC, {thumb(0xBF00, 0xF240), thumb(0x0001, 0x4770)});  // nop; movw r0, #1; bx lr
        for (const std::uint32_t expected : {1u, operation == kNopArm ? 1u : 2u}) {
            rig.core.set_reg(14, 8);
            rig.core.set_reg(15, 0);
            CHECK(rig.core.run(4).cycles == 4 && rig.core.reg(0) == expected && rig.core.pc() == 8);
            rig.load(0xA000, {thumb(0x0002, 0x4770)});  // movw r0, #2
            CHECK(rig.core.run(2).cycles == 2 && rig.core.pc() == 12 && !rig.diag.stopped());
        }
    }
}

// Two memories in turn at one virtual address: each runs its own code, although nothing
// invalidates the instruction cache, which goes by physical addresses. (The translator
// numbers the memories; those that came after a larger one once shared their numbers.)
TEST(arm_code_of_each_memory) {
    Rig rig;
    constexpr std::uint32_t kFirst = 0x0200'0000;
    constexpr std::uint32_t kSecond = 0x0300'0000;
    constexpr std::uint32_t kSection = 0xC02;
    std::vector<std::uint8_t> first(0x20'0000);
    std::vector<std::uint8_t> second(0x10'0000);
    const std::uint32_t one[2] = {mov_imm(5, 1), bx(14)};
    const std::uint32_t two[2] = {mov_imm(5, 2), bx(14)};
    std::memcpy(first.data(), one, sizeof one);
    std::memcpy(second.data(), two, sizeof two);
    rig.core.map_ram(kFirst, first.data(), static_cast<std::uint32_t>(first.size()));
    rig.core.map_ram(kSecond, second.data(), static_cast<std::uint32_t>(second.size()));
    rig.load(0x4000, {kSection, kFirst | kSection});  // 0x000xxxxx: the scratch buffer; 0x001xxxxx: the first memory
    rig.load(0, {
                    mcr(15, 0, 0, 2, 0, 0),  // 00: mcr p15, 0, r0, c2, c0, 0   (TTBR0)
                    mcr(15, 0, 1, 3, 0, 0),  // 04: mcr p15, 0, r1, c3, c0, 0   (DACR)
                    mrc(15, 0, 2, 1, 0, 0),  // 08: mrc p15, 0, r2, c1, c0, 0
                    orr_imm(2, 2, 1),        // 0C: orr r2, r2, #1              (M)
                    mcr(15, 0, 2, 1, 0, 0),  // 10: mcr p15, 0, r2, c1, c0, 0   (SCTLR)
                    bl(0x14, 0x10'0000),     // 14: bl 0x100000
                    add_imm(6, 5, 0),        // 18: add r6, r5, #0
                    str(3, 0, 4),            // 1C: str r3, [r0, #4]            (0x001xxxxx: the second memory)
                    mcr(15, 0, 0, 8, 7, 0),  // 20: mcr p15, 0, r0, c8, c7, 0   (TLBIALL)
                    bl(0x24, 0x10'0000),     // 24: bl 0x100000
                    b(0x28, 0x28),           // 28: b .
                });
    rig.core.set_reg(0, 0x4000);
    rig.core.set_reg(1, 1);
    rig.core.set_reg(3, kSecond | kSection);
    rig.core.run(20);
    CHECK(rig.core.pc() == 0x28 && rig.core.reg(6) == 1 && rig.core.reg(5) == 2 && !rig.diag.stopped());
}

// A page of code that is given other memory: the invalidation of that one page is enough.
TEST(arm_code_of_remapped_page) {
    Rig rig;
    rig.load(0x4000, {0xC02, 0x5001});  // the first megabyte at itself; the second in pages
    rig.load(0x5000, {0x6012});         // 0x00100xxx -> 0x00006xxx
    rig.load(0x6000, {mov_imm(5, 1), bx(14)});
    rig.load(0x9000, {mov_imm(5, 2), bx(14)});
    rig.load(0, {
                    mcr(15, 0, 0, 2, 0, 0),  // 00: TTBR0 from r0
                    mcr(15, 0, 1, 3, 0, 0),  // 04: DACR from r1
                    mrc(15, 0, 2, 1, 0, 0),  // 08
                    orr_imm(2, 2, 1),        // 0C: M
                    mcr(15, 0, 2, 1, 0, 0),  // 10: SCTLR
                    bl(0x14, 0x10'0000),     // 14
                    add_imm(6, 5, 0),        // 18: add r6, r5, #0
                    str(3, 7, 0),            // 1C: 0x00100xxx -> 0x00009xxx
                    mcr(15, 0, 8, 8, 7, 1),  // 20: TLBIMVA from r8
                    bl(0x24, 0x10'0000),     // 24
                    b(0x28, 0x28),           // 28
                });
    rig.core.set_reg(0, 0x4000);
    rig.core.set_reg(1, 1);
    rig.core.set_reg(3, 0x9012);
    rig.core.set_reg(7, 0x5000);
    rig.core.set_reg(8, 0x10'0000);
    rig.core.run(20);
    CHECK(rig.core.pc() == 0x28 && rig.core.reg(6) == 1 && rig.core.reg(5) == 2 && !rig.diag.stopped());
}

// An instruction on two pages, and the second is given other memory.
TEST(arm_code_on_two_pages) {
    Rig rig;
    const std::uint32_t one = t2_movw(5, 1);
    const std::uint32_t two = t2_movw(5, 2);
    rig.load(0x4000, {0xC02, 0x5001});
    rig.load(0x5000, {0x6012, 0x7012});  // 0x00100xxx -> 0x00006xxx, 0x00101xxx -> 0x00007xxx
    rig.load(0x6FFC, {thumb(0xBF00, one & 0xFFFF)});
    rig.load(0x7000, {thumb(one >> 16, 0x4770)});  // and bx lr
    rig.load(0x9000, {thumb(two >> 16, 0x4770)});
    rig.load(0, {
                    mcr(15, 0, 0, 2, 0, 0),  // 00: TTBR0 from r0
                    mcr(15, 0, 1, 3, 0, 0),  // 04: DACR from r1
                    mrc(15, 0, 2, 1, 0, 0),  // 08
                    orr_imm(2, 2, 1),        // 0C: M
                    mcr(15, 0, 2, 1, 0, 0),  // 10: SCTLR
                    0xE12FFF39,              // 14: blx r9
                    0xE12FFF39,              // 18
                    add_imm(6, 5, 0),        // 1C
                    str(3, 7, 4),            // 20: 0x00101xxx -> 0x00009xxx
                    mcr(15, 0, 8, 8, 7, 1),  // 24: TLBIMVA from r8
                    0xE12FFF39,              // 28
                    b(0x2C, 0x2C),           // 2C
                });
    rig.core.set_reg(0, 0x4000);
    rig.core.set_reg(1, 1);
    rig.core.set_reg(3, 0x9012);
    rig.core.set_reg(7, 0x5000);
    rig.core.set_reg(8, 0x10'1000);
    rig.core.set_reg(9, 0x10'0FFF);
    rig.core.run(30);
    CHECK(rig.core.pc() == 0x2C && rig.core.reg(6) == 1 && rig.core.reg(5) == 2 && !rig.diag.stopped());
}

// Two blocks of one page, made before and after the host changed what both cover, and then
// the change is undone: each is compared with what it was made from, not the page alone.
TEST(arm_code_dropped_when_mixed) {
    Rig rig;
    rig.load(0, {
                    bl(0, 0x9004),     // 00: bl 0x9004
                    bl(4, 0x9000),     // 04: bl 0x9000
                    kIciallu,          // 08
                    bl(0xC, 0x9000),   // 0C: bl 0x9000
                    add_imm(5, 0, 0),  // 10: add r5, r0, #0
                    bl(0x14, 0x9004),  // 14: bl 0x9004
                    b(0x18, 0x18),     // 18: b .
                });
    rig.load(0x9000, {kNopArm, mov_imm(0, 1), bx(14)});
    CHECK(rig.core.run(3).cycles == 3 && rig.core.reg(0) == 1 && rig.core.pc() == 4);
    rig.load(0x9004, {mov_imm(0, 2)});
    CHECK(rig.core.run(4).cycles == 4 && rig.core.reg(0) == 2 && rig.core.pc() == 8);
    rig.load(0x9004, {mov_imm(0, 1)});
    CHECK(rig.core.run(1 + 4 + 1 + 3).cycles == 9 && rig.core.pc() == 0x18 && !rig.diag.stopped());
    CHECK(rig.core.reg(5) == 1 && rig.core.reg(0) == 1);
}

// A core's own stores to a page: fast while it has no code, seen by the translator at once
// when it has, and in every address space whose translations are kept.
TEST(arm_stores_to_code) {
    Rig rig;
    const std::uint32_t asid = mcr(15, 0, 4, 13, 0, 1);  // CONTEXTIDR from r4
    rig.load(0x4000, {0xC02});                           // the first megabyte at itself
    rig.load(0, {
                    mcr(15, 0, 0, 2, 0, 0),  // 00: TTBR0 from r0
                    mcr(15, 0, 1, 3, 0, 0),  // 04: DACR from r1
                    mrc(15, 0, 2, 1, 0, 0),  // 08
                    orr_imm(2, 2, 1),        // 0C: M
                    mcr(15, 0, 2, 1, 0, 0),  // 10: SCTLR
                    mov_imm(4, 1),
                    asid,              // 14: the first address space
                    str(6, 3, 0x100),  // 1C: a store to the page while it has no code
                    str(7, 3, 0),      // 20: the routine: 1
                    mov_imm(4, 2),
                    asid,              // 24: the second address space
                    bl(0x2C, 0x9000),  // 2C: runs it
                    kNopArm,           // 30
                    mov_imm(4, 1),
                    asid,              // 34: back in the first
                    str(8, 3, 0),      // 3C: the routine: 2
                    bl(0x40, 0x9000),  // 40: runs that
                    str(7, 3, 0),      // 44: 1 again
                    mov_imm(4, 2),
                    asid,              // 48
                    bl(0x50, 0x9000),  // 50
                    b(0x54, 0x54),     // 54
                });
    // The routine adds 1 or 16 to r5; its first instruction is what the program stores.
    rig.load(0x9004, {add_imm(5, 0, 0), bx(14)});
    rig.core.set_reg(0, 0x4000);
    rig.core.set_reg(1, 1);
    rig.core.set_reg(3, 0x9000);
    rig.core.set_reg(7, add_imm(0, 5, 1));
    rig.core.set_reg(8, add_imm(0, 5, 16));
    rig.core.run(22 + 3 * 3);
    CHECK(!rig.diag.stopped() && rig.core.pc() == 0x54 && rig.core.reg(5) == 1 + 16 + 1);
}

// N, Z, C and V of sums and differences, where they change: a host may make them all at once.
TEST(arm_flags_of_sums) {
    const std::uint32_t values[] = {0, 1, 5, 0x7FFFFFFF, 0x80000000, 0x80000001, 0xFFFFFFFB, 0xFFFFFFFF};
    struct Kind {
        std::uint32_t code;
        bool subtract, swapped, immediate;
        std::uint32_t by;  // what an immediate one takes
    };
    const Kind kinds[] = {
        {0xE0902001, false, false, false, 0},          // adds r2, r0, r1
        {0xE0502001, true, false, false, 0},           // subs r2, r0, r1
        {0xE0702001, true, true, false, 0},            // rsbs r2, r0, r1
        {0xE2902000, false, false, true, 0},           // adds r2, r0, #0
        {0xE2902005, false, false, true, 5},           // adds r2, r0, #5
        {0xE29024FF, false, false, true, 0xFF000000},  // adds r2, r0, #0xFF000000
        {0xE2902102, false, false, true, 0x80000000},  // adds r2, r0, #0x80000000
        {0xE2502000, true, false, true, 0},            // subs r2, r0, #0
        {0xE2502005, true, false, true, 5},            // subs r2, r0, #5
        {0xE25024FF, true, false, true, 0xFF000000},   // subs r2, r0, #0xFF000000
        {0xE2502102, true, false, true, 0x80000000},   // subs r2, r0, #0x80000000
    };
    for (const Kind& kind : kinds) {
        Rig rig;
        rig.load(0, {kind.code, 0xE10F3000, b(8, 0)});  // mrs r3, cpsr; again
        for (const std::uint32_t first : values) {
            for (const std::uint32_t second : values) {
                rig.core.set_reg(0, first);
                rig.core.set_reg(1, second);
                rig.core.run(3);
                const std::uint32_t x = kind.swapped ? second : first;
                const std::uint32_t named = kind.swapped ? first : second;
                const std::uint32_t y = kind.immediate ? kind.by : named;
                const std::uint32_t result = kind.subtract ? x - y : x + y;
                const bool carry = kind.subtract ? x >= y : result < x;
                const bool overflow = ((x ^ result) & (kind.subtract ? x ^ y : ~(x ^ y))) >> 31;
                const std::uint32_t flags =
                    (result >> 31) << 3 | (result == 0 ? 4u : 0u) | (carry ? 2u : 0u) | (overflow ? 1u : 0u);
                CHECK(rig.core.reg(2) == result && rig.core.reg(3) >> 28 == flags);
                if (kind.immediate)
                    break;
            }
        }
    }
    for (const bool subtract : {false, true}) {  // Thumb's #0xFFFFFFFF, which the host takes as 1 the other way round
        for (const std::uint32_t x : values) {
            Rig rig;
            rig.load(0, {0xE28F1001, 0xE12FFF11,
                         subtract ? 0x32FFF1B0u : 0x32FFF110u,  // add r1, pc, #1; bx r1; adds.w/subs.w
                         0x8300F3EF, 0xE7FEE7FE});              // mrs r3, cpsr; b .
            rig.core.set_reg(0, x);
            rig.core.run(4);
            const std::uint32_t y = 0xFFFFFFFF;
            const std::uint32_t result = subtract ? x - y : x + y;
            const bool carry = subtract ? x >= y : result < x;
            const bool overflow = ((x ^ result) & (subtract ? x ^ y : ~(x ^ y))) >> 31;
            const std::uint32_t flags =
                (result >> 31) << 3 | (result == 0 ? 4u : 0u) | (carry ? 2u : 0u) | (overflow ? 1u : 0u);
            CHECK(rig.core.reg(2) == result && rig.core.reg(3) >> 28 == flags);
        }
    }
}

// STM and LDM on one page, over the end of one, and onto code that has run.
TEST(arm_many_registers_and_pages) {
    for (const std::uint32_t at : {0x9100u, 0x8FF0u, 0x8FFCu, 0x8FE4u}) {
        Rig rig;
        rig.load(0, {0xE8AC00FF, 0xE91C0F00, 0xE51C0020,
                     b(0xC, 0xC)});  // stmia r12!, {r0-r7}; ldmdb r12, {r8-r11}; ldr r0, [r12, #-32]
        for (unsigned n = 0; n < 8; n++)
            rig.core.set_reg(n, 0x11111111 * (n + 1));
        rig.core.set_reg(12, at);
        rig.core.run(3);
        CHECK(!rig.diag.stopped() && rig.core.reg(12) == at + 32 && rig.core.reg(0) == 0x11111111);
        for (unsigned n = 8; n < 12; n++)
            CHECK(rig.core.reg(n) == 0x11111111 * (n - 3));
        for (unsigned n = 0; n < 32; n++)
            CHECK(rig.ram->bytes()[at + n] == 0x11 * (n / 4 + 1));
    }
    {
        Rig rig;  // the pages at 0x10000 and 0x11000 are the ones at 0xA000 and 0x9000
        rig.load(0x4000, {0x5001});
        for (std::uint32_t n = 0; n < 16; n++)
            rig.load(0x5000 + 4 * n, {n << 12 | 0x32});
        rig.load(0x5040, {0xA032, 0x9032});
        rig.load(0, {
                        mcr(15, 0, 0, 2, 0, 0),  // TTBR0 from r0
                        mcr(15, 0, 1, 3, 0, 0),  // DACR from r1
                        mrc(15, 0, 2, 1, 0, 0),
                        orr_imm(2, 2, 1),
                        mcr(15, 0, 2, 1, 0, 0),  // SCTLR
                        0xE8AC01F0,              // 14: stmia r12!, {r4-r8}
                        0xE91C0F00,              // 18: ldmdb r12, {r8-r11}
                        b(0x1C, 0x1C),
                    });
        rig.core.set_reg(0, 0x4000);
        rig.core.set_reg(1, 1);
        for (unsigned n = 4; n < 9; n++)
            rig.core.set_reg(n, 0x11111111 * n);
        rig.core.set_reg(12, 0x10FF8);
        rig.core.run(7);
        CHECK(!rig.diag.stopped() && rig.core.pc() == 0x1C);
        const auto word = [&](std::uint32_t at) {
            std::uint32_t value = 0;
            std::memcpy(&value, rig.ram->bytes().data() + at, 4);
            return value;
        };
        CHECK(word(0xAFF8) == 0x44444444 && word(0xAFFC) == 0x55555555 && word(0xB000) == 0);
        CHECK(word(0x9000) == 0x66666666 && word(0x9004) == 0x77777777 && word(0x9008) == 0x88888888);
        CHECK(rig.core.reg(8) == 0x55555555 && rig.core.reg(9) == 0x66666666 && rig.core.reg(11) == 0x88888888);
    }
    Rig rig;
    rig.load(0, {
                    bl(0, 0x9000),  // 00
                    0xE88C0006,     // 04: stmia r12, {r1, r2}: the routine
                    bl(8, 0x9000),  // 08
                    b(0xC, 0xC),    // 0C
                });
    rig.load(0x9000, {add_imm(5, 5, 1), kNopArm, bx(14)});
    rig.core.set_reg(1, kNopArm);
    rig.core.set_reg(2, add_imm(5, 5, 16));
    rig.core.set_reg(12, 0x9000);
    rig.core.run(1 + 3 + 1 + 1 + 3);
    CHECK(!rig.diag.stopped() && rig.core.pc() == 0xC && rig.core.reg(5) == 17);
}

// RAM that the core sees at two addresses: the scratch buffer is at 0 and 0x1F000000.
constexpr std::uint32_t kAlias = 0x1F000000;
void map_alias(Rig& rig) { rig.core.map_ram(kAlias, rig.ram->bytes().data(), kRamSize); }

// Code rewritten and invalidated through one address is new at the other too.
TEST(arm_code_dropped_through_alias) {
    Rig rig;
    map_alias(rig);
    rig.load(0, {
                    bl(0, 0x9000),    // 00: bl 0x9000
                    str(2, 1, 0),     // 04: str r2, [r1]             (the routine, at its other address)
                    kIcimvau,         // 08: mcr p15, 0, r1, c7, c5, 1
                    bl(0xC, 0x9000),  // 0C: bl 0x9000
                    b(0x10, 0x10),    // 10: b .
                });
    rig.load(0x9000, {mov_imm(0, 1), bx(14)});
    rig.core.set_reg(1, kAlias + 0x9000);
    rig.core.set_reg(2, mov_imm(0, 2));
    CHECK(rig.core.run(3).cycles == 3 && rig.core.reg(0) == 1);
    CHECK(rig.core.run(5).cycles == 5 && rig.core.pc() == 0x10 && rig.core.reg(0) == 2);
}

// The same without a pause anywhere: the operation is in the middle of a run, and the
// run goes on with the new code and an exact count.
TEST(arm_code_dropped_in_own_block) {
    for (const std::uint32_t operation : {kIcimvau, kIciallu, kIcialluis}) {
        Rig rig;
        map_alias(rig);
        rig.load(0, {
                        bl(0, 0x9000),     // 00: bl 0x9000
                        str(2, 1, 0),      // 04: str r2, [r1]
                        operation,         // 08: the operation
                        add_imm(3, 3, 1),  // 0C: add r3, r3, #1
                        bl(0x10, 0x9000),  // 10: bl 0x9000
                        kWfi,              // 14: wfi
                    });
        rig.load(0x9000, {mov_imm(0, 1), bx(14)});
        rig.core.set_reg(1, kAlias + 0x9000);
        rig.core.set_reg(2, mov_imm(0, 2));
        const RunResult r = rig.core.run(100);
        CHECK(r.reason == StopReason::Sleep && r.cycles == 3 + 2 + 1 + 3 + 1 && rig.core.instructions() == r.cycles);
        CHECK(rig.core.reg(0) == 2 && rig.core.reg(3) == 1 && !rig.diag.stopped());
    }
    // In a Thumb IT block, which the translator runs as one piece.
    Rig rig;
    map_alias(rig);
    rig.load(0x100, {
                        thumb(0x4280, 0xBF04),  // 100: cmp r0, r0; itt eq
                        thumb(0xEE07, 0x1F35),  // 104: mcreq p15, 0, r1, c7, c5, 1
                        thumb(0x3301, 0x3301),  // 108: addeq r3, #1; adds r3, #1
                        thumb(0xE7FE, 0xBF00),  // 10C: b .
                    });
    rig.core.set_reg(1, kAlias + 0x9000);
    rig.core.set_reg(15, 0x101);
    const RunResult r = rig.core.run(20);
    CHECK(r.cycles == 20 && r.reason == StopReason::Budget && rig.core.pc() == 0x10C && rig.core.reg(3) == 2);
}

// One page invalidated: a small one goes, and of a section all that is known of it, in this address space, in one that
// is not current, however long ago it was, and in another core.
TEST(arm_one_translation_dropped) {
    enum class Where { Here, OtherSpace, LongAway, OtherCore };
    for (const bool section : {false, true}) {
        for (const Where where : {Where::Here, Where::OtherSpace, Where::LongAway, Where::OtherCore}) {
            Rig rig;
            std::vector<std::uint8_t> more(0x10000);
            ArmCore second(1, rig.bus, rig.diag);
            second.map_ram(0, rig.ram->bytes().data(), kRamSize);
            rig.core.map_ram(0x00100000, more.data(), more.size());
            second.map_ram(0x00100000, more.data(), more.size());
            rig.core.on_shared_maintenance = [&](const ArmMaintenance& m) { second.apply(m); };
            ArmCore& core = where == Where::OtherCore ? second : rig.core;

            rig.load(0x4000, {0x00000402, 0x00000000, section ? 0x00020402u : 0x00005001u});  // 0x002xxxxx, not global
            rig.load(0x5000 + 4 * 0xE, {0x0000E832, 0x0000F832});
            rig.load(0xE100, {0xA1});
            rig.load(0xF100, {0xA2});
            more[0xE100] = 0xB1;
            more[0xF100] = 0xB2;
            rig.load(0, {
                            mcr(15, 0, 0, 2, 0, 0),  // 00: TTBR0 from r0
                            mcr(15, 0, 1, 3, 0, 0),  // 04: DACR from r1
                            mrc(15, 0, 2, 1, 0, 0),
                            orr_imm(2, 2, 1),        // M
                            orr_imm(2, 2, 0x202),    // AFE
                            mcr(15, 0, 2, 1, 0, 0),  // 14: SCTLR
                            ldr(4, 10, 0),           // 18: ldr r4, [r10]
                            ldr(5, 11, 0),           // 1C: ldr r5, [r11]
                            b(0x20, 0x20),
                        });
            core.set_reg(0, 0x4000);
            core.set_reg(1, 1);
            core.set_reg(10, 0x0020E100);
            core.set_reg(11, 0x0020F100);
            core.run(9);
            CHECK(core.pc() == 0x20 && core.reg(4) == 0xA1 && core.reg(5) == 0xA2);

            // The table changes, and one address is invalidated. Of the small pages that is only one.
            if (section) {
                rig.load(0x4008, {0x00120402});
            } else {
                rig.load(0x5000 + 4 * 0xE, {0x0010E832});
            }
            std::vector<std::uint32_t> p;
            if (where == Where::OtherSpace || where == Where::LongAway)
                p.push_back(mcr(15, 0, 6, 13, 0, 1));                             // CONTEXTIDR from r6
            p.push_back(mcr(15, 0, 7, 8, where == Where::OtherCore ? 3 : 7, 1));  // TLBIMVA(IS) from r7
            for (unsigned n = 0; where == Where::LongAway && n < 20; n++)
                p.push_back(mcr(15, 0, 8, 8, 7, 1));  // of another page
            if (where == Where::OtherSpace || where == Where::LongAway)
                p.push_back(mcr(15, 0, 9, 13, 0, 1));  // CONTEXTIDR from r9
            for (std::uint32_t n = 0; n < p.size(); n++)
                rig.load(0x100 + 4 * n, {p[n]});
            rig.core.set_reg(6, 1);
            rig.core.set_reg(7, section ? 0x00203000 : 0x0020E000);
            rig.core.set_reg(8, 0x00309000);
            rig.core.set_reg(9, 0);
            rig.core.set_reg(15, 0x100);
            rig.core.run(p.size());
            CHECK(!rig.diag.stopped() && rig.core.pc() == 0x100 + 4 * p.size());

            core.set_reg(15, 0x18);
            core.run(3);
            CHECK(core.pc() == 0x20 && core.reg(4) == 0xB1 && core.reg(5) == (section ? 0xB2u : 0xA2u));
        }
    }
}

// The same address again with the coprocessor off and on, a vector length and another mode: what was translated for one
// is not run for the other.
TEST(arm_same_address_other_state) {
    constexpr std::uint32_t kFpexcR1 = 0xEEE81A10;
    constexpr std::uint32_t kFpscrR1 = 0xEEE11A10;  // vmsr fpexc, r1; vmsr fpscr, r1
    constexpr std::uint32_t kEnable = 0x40000000;
    constexpr std::uint32_t kAccess = 0x00F00000;
    constexpr std::uint32_t kOne = 0x3F800000;
    constexpr std::uint32_t kLength2 = 0x00010000;
    Rig rig;
    rig.load(0, {b(0, 0x100), b(4, 0x40)});
    rig.load(0x40, {add_imm(10, 10, 1), 0xE1B0F00E});  // undefined: add r10, r10, #1; movs pc, lr
    rig.load(0x400, {0xEE344A08, bx(14)});             // vadd.f32 s8, s8, s16
    std::vector<std::uint32_t> p;
    const auto set = [&](std::uint32_t value, std::uint32_t operation) {
        p.insert(p.end(), {movw(1, value & 0xFFFF), movt(1, value >> 16), operation});
    };
    const auto call = [&] { p.push_back(bl(static_cast<std::uint32_t>(0x100 + 4 * p.size()), 0x400)); };
    set(kAccess, mcr(15, 0, 1, 1, 0, 2));  // CPACR
    set(kEnable, kFpexcR1);
    set(0, 0xEE041A10);     // vmov s8, r1
    set(0, 0xEE041A90);     // vmov s9, r1
    set(kOne, 0xEE081A10);  // vmov s16, r1
    set(kOne, 0xEE081A90);  // vmov s17, r1
    call();                 // s8 = 1
    set(0, kFpexcR1);
    call();  // undefined
    set(kEnable, kFpexcR1);
    call();  // 2
    set(kLength2, kFpscrR1);
    call();  // undefined
    set(0, kFpscrR1);
    call();                       // 3
    p.push_back(0xEE142A10);      // vmov r2, s8
    p.push_back(0xEE143A90);      // vmov r3, s9
    set(0x900001D3, 0xE129F001);  // msr cpsr_fc, r1: N and V
    p.push_back(0xE10F4000);      // mrs r4, cpsr
    p.push_back(movw(13, 0x1111));
    set(0x000001DF, 0xE121F001);  // msr cpsr_c, r1: system mode
    p.push_back(0xE10F5000);      // mrs r5, cpsr
    p.push_back(movw(13, 0x2222));
    set(0x000001D3, 0xE121F001);  // and back
    p.push_back(add_imm(6, 13, 0));
    set(0x000001D3, 0xE129F001);  // no flags
    p.push_back(0xE10F7000);      // mrs r7, cpsr
    p.push_back(b(static_cast<std::uint32_t>(0x100 + 4 * p.size()), static_cast<std::uint32_t>(0x100 + 4 * p.size())));
    for (std::size_t n = 0; n < p.size(); n++)
        rig.load(static_cast<std::uint32_t>(0x100 + 4 * n), {p[n]});
    rig.core.run(200);
    CHECK(!rig.diag.stopped() && rig.core.pc() == 0x100 + 4 * (p.size() - 1) && rig.core.reg(10) == 2);
    CHECK(rig.core.reg(2) == 0x40400000 && rig.core.reg(3) == 0);
    CHECK(rig.core.reg(4) == 0x900001D3 && rig.core.reg(5) == 0x900001DF && rig.core.reg(6) == 0x1111 &&
          rig.core.reg(7) == 0x1D3);
}

constexpr std::uint32_t kStarted = 0x12C;  // where the program of load_with_memory ends

// A program that lets the coprocessors of VFP and NEON in and has the MMU and the bits `control` of SCTLR on, with the
// first megabyte as normal memory and its table at 0x4000. A data abort puts DFSR in r10 and DFAR in r11, and ends at
// `aborted`.
void load_with_memory(Rig& rig, std::uint32_t aborted, std::uint32_t control = 0) {
    rig.load(0, {b(0, 0x100)});
    rig.load(0x10, {b(0x10, aborted - 8)});
    rig.load(aborted - 8, {mrc(15, 0, 10, 5, 0, 0), mrc(15, 0, 11, 6, 0, 0), b(aborted, aborted)});
    rig.load(0x4000, {0x1C0E});
    rig.load(0x100, {
                        0xE3A0'060F,                 // 100: mov r0, #0xF00000
                        mcr(15, 0, 0, 1, 0, 2),      // 104: mcr p15, 0, r0, c1, c0, 2   (CPACR)
                        0xE3A0'0101,                 // 108: mov r0, #0x40000000
                        0xEEE8'0A10,                 // 10C: vmsr fpexc, r0
                        movw(0, 0x4000),             // 110: movw r0, #0x4000
                        mcr(15, 0, 0, 2, 0, 0),      // 114: mcr p15, 0, r0, c2, c0, 0   (TTBR0)
                        mov_imm(0, 1),               // 118: mov r0, #1
                        mcr(15, 0, 0, 3, 0, 0),      // 11C: mcr p15, 0, r0, c3, c0, 0   (DACR: domain 0 is a client)
                        mrc(15, 0, 0, 1, 0, 0),      // 120: mrc p15, 0, r0, c1, c0, 0
                        orr_imm(0, 0, 1 | control),  // 124: orr r0, r0, #...
                        mcr(15, 0, 0, 1, 0, 0),      // 128: mcr p15, 0, r0, c1, c0, 0   (SCTLR)
                        b(kStarted, kStarted),       // 12C: b .
                    });
}

// What the loads and stores of several registers, of doublewords and of the floating-point unit ask of an address
// whatever SCTLR.A says, and the alignment that a NEON instruction names itself: a data abort before anything is done.
TEST(arm_aligned_only) {
    struct Case {
        std::uint32_t word;  // with r5 or sp as its base
        unsigned multiple;   // of which the address has to be one
        bool stores = false;
        std::int32_t first = 0;  // where it begins, from there
        bool is_thumb = false;
    };
    const std::vector<Case> cases = {
        {0xE8B5'0003, 4},                             // ldm r5!, {r0, r1}
        {0xE895'0001, 4},                             // ldm r5, {r0}
        {0xE8A5'0003, 4, true},                       // stm r5!, {r0, r1}
        {0xE92D'0003, 4, true, -8},                   // push {r0, r1}
        {0xE52D'4004, 1, true},                       // push {r4}, which is a str
        {0xE49D'4004, 1},                             // pop {r4}, an ldr
        {0xE1C5'00D0, 4},                             // ldrd r0, r1, [r5]
        {0xE1C5'00F0, 4, true},                       // strd r0, r1, [r5]
        {0xF895'0A00, 4},                             // rfeia r5
        {0xF8CD'0513, 4, true},                       // srsia sp, #19
        {0xED95'0A00, 4},                             // vldr s0, [r5]
        {0xED85'0A00, 4, true},                       // vstr s0, [r5]
        {0xED95'0B00, 4},                             // vldr d0, [r5]
        {0xED85'0B00, 4, true},                       // vstr d0, [r5]
        {0xECB5'0A03, 4},                             // vldm r5!, {s0-s2}
        {0xECA5'0A03, 4, true},                       // vstm r5!, {s0-s2}
        {0xECB5'0B04, 4},                             // vldm r5!, {d0, d1}
        {0xECA5'0B04, 4, true},                       // vstm r5!, {d0, d1}
        {0xF425'078F, 1},                             // vld1.32 {d0}, [r5]
        {0xF425'079F, 8},                             // vld1.32 {d0}, [r5:64]
        {0xF425'0AAF, 16},                            // vld1.32 {d0, d1}, [r5:128]
        {0xF425'02BF, 32},                            // vld1.32 {d0-d3}, [r5:256]
        {0xF405'02BF, 32, true},                      // vst1.32 {d0-d3}, [r5:256]
        {0xF425'005F, 8},                             // vld4.16 {d0-d3}, [r5:64]
        {0xF405'005F, 8, true},                       // vst4.16 {d0-d3}, [r5:64]
        {0xF4A5'041F, 2},                             // vld1.16 {d0[0]}, [r5:16]
        {0xF4A5'080F, 1},                             // vld1.32 {d0[0]}, [r5]
        {0xF4A5'083F, 4},                             // vld1.32 {d0[0]}, [r5:32]
        {0xF485'083F, 4, true},                       // vst1.32 {d0[0]}, [r5:32]
        {0xF4A5'011F, 2},                             // vld2.8 {d0[0], d1[0]}, [r5:16]
        {0xF4A5'051F, 4},                             // vld2.16 {d0[0], d1[0]}, [r5:32]
        {0xF4A5'091F, 8},                             // vld2.32 {d0[0], d1[0]}, [r5:64]
        {0xF4A5'060F, 1},                             // vld3.16 {d0[0]-d2[0]}, [r5]
        {0xF4A5'031F, 4},                             // vld4.8 {d0[0]-d3[0]}, [r5:32]
        {0xF4A5'071F, 8},                             // vld4.16 {d0[0]-d3[0]}, [r5:64]
        {0xF4A5'0B1F, 8},                             // vld4.32 {d0[0]-d3[0]}, [r5:64]
        {0xF4A5'0B2F, 16},                            // vld4.32 {d0[0]-d3[0]}, [r5:128]
        {0xF4A5'0C5F, 2},                             // vld1.16 {d0[]}, [r5:16]
        {0xF4A5'0C9F, 4},                             // vld1.32 {d0[]}, [r5:32]
        {0xF4A5'0D1F, 2},                             // vld2.8 {d0[], d1[]}, [r5:16]
        {0xF4A5'0D5F, 4},                             // vld2.16 {d0[], d1[]}, [r5:32]
        {0xF4A5'0D9F, 8},                             // vld2.32 {d0[], d1[]}, [r5:64]
        {0xF4A5'0F1F, 4},                             // vld4.8 {d0[]-d3[]}, [r5:32]
        {0xF4A5'0F5F, 8},                             // vld4.16 {d0[]-d3[]}, [r5:64]
        {0xF4A5'0F9F, 8},                             // vld4.32 {d0[]-d3[]}, [r5:64]
        {0xF4A5'0FDF, 16},                            // vld4.32 {d0[]-d3[]}, [r5:128]
        {thumb(0xB503, 0xE7FE), 4, true, -12, true},  // push {r0, r1, lr}
        {thumb(0xCD01, 0xE7FE), 4, false, 0, true},   // ldm r5!, {r0}
        {thumb(0xE9D5, 0x0100), 4, false, 0, true},   // ldrd r0, r1, [r5]
        {thumb(0xE9C5, 0x0100), 4, true, 0, true},    // strd r0, r1, [r5]
        {thumb(0xF84D, 0x4D04), 1, true, 0, true},    // push.w {r4}, a str
        {thumb(0xF855, 0x0B04), 1, false, 0, true},   // ldr.w r0, [r5], #4
    };
    constexpr std::uint32_t kCode = 0x400;
    constexpr std::uint32_t kData = 0x4FE0;
    constexpr std::uint32_t kAround = 0x40;
    constexpr std::uint32_t kAborted = 0x88;
    constexpr std::uint32_t kReturn = 0x1D0;  // where RFE goes with what lies everywhere, kReturn | kSvcMode
    Rig rig;
    load_with_memory(rig, kAborted);
    rig.load(kReturn, {b(kReturn, kReturn)});
    for (std::size_t n = 0; n < cases.size(); n++) {
        const auto at = static_cast<std::uint32_t>(kCode + 8 * n);
        rig.load(at, {cases[n].word, cases[n].is_thumb ? thumb(0xE7FE, 0xE7FE) : b(at + 4, at + 4)});
    }
    CHECK(rig.core.run(20).cycles == 20 && rig.core.pc() == kStarted);
    const std::uint32_t before = rig.core.cpsr();

    const auto data = rig.ram->bytes().subspan(kData - kAround, 3 * kAround);
    for (std::size_t n = 0; n < cases.size(); n++) {
        const Case& c = cases[n];
        const auto at = static_cast<std::uint32_t>(kCode + 8 * n);
        for (std::uint32_t off = 0; off < 32; off++) {  // across the end of a page, too
            for (std::uint32_t where = kData - kAround; where < kData + 2 * kAround; where += 4)
                rig.load(where, {c.stores ? 0xA5A5'A5A5 : kReturn | kSvcMode});
            const std::vector<std::uint8_t> old(data.begin(), data.end());
            rig.core.set_cpsr(before);
            rig.core.set_reg(0, 0x0123'4567);
            rig.core.set_reg(4, 0x89AB'CDEF);
            rig.core.set_reg(5, kData + off);
            rig.core.set_reg(13, kData + off);
            rig.core.set_reg(10, 0);
            rig.core.set_reg(15, at | (c.is_thumb ? 1u : 0u));
            rig.core.run(6);
            const bool fine = off % c.multiple == 0;
            const bool same = std::ranges::equal(data, old);
            const bool aborted = rig.core.pc() == kAborted;
            if (rig.diag.stopped() || aborted == fine || same != (aborted || !c.stores)) {
                throw TestFailure(
                    std::format("{:08X} at {:X}: {}", c.word, kData + off, aborted ? "an abort" : "none"));
            }
            if (aborted) {
                CHECK(rig.mode() == kAbt && rig.core.reg(14) == at + 8 && rig.core.reg(5) == kData + off);
                CHECK((rig.core.reg(10) & 0xC0F) == (c.stores ? 0x801u : 0x001u));  // an alignment fault, and of what
                CHECK(rig.core.reg(11) == kData + off + static_cast<std::uint32_t>(c.first));
            }
        }
    }
}

// Where the memory is a device or strongly ordered, and everywhere with SCTLR.A, every access has to be at a multiple
// of its size, or of its elements'.
TEST(arm_aligned_by_memory) {
    struct Case {
        std::uint32_t word = 0;  // with r5 as its base
        unsigned multiple = 0;   // of which the address has to be one there
        bool stores = false, always = false;
    };
    constexpr std::array<Case, 18> kCases = {{
        {0xE595'0000, 4},               // ldr r0, [r5]
        {0xE1D5'00B0, 2},               // ldrh r0, [r5]
        {0xE1D5'00F0, 2},               // ldrsh r0, [r5]
        {0xE5D5'0000, 1},               // ldrb r0, [r5]
        {0xE585'0000, 4, true},         // str r0, [r5]
        {0xE1C5'00B0, 2, true},         // strh r0, [r5]
        {0xE5C5'0000, 1, true},         // strb r0, [r5]
        {0xE1C5'00D0, 4, false, true},  // ldrd r0, r1, [r5]
        {0xED95'0B00, 4, false, true},  // vldr d0, [r5]
        {0xF425'070F, 1},               // vld1.8 {d0}, [r5]
        {0xF425'074F, 2},               // vld1.16 {d0}, [r5]
        {0xF425'078F, 4},               // vld1.32 {d0}, [r5]
        {0xF425'07CF, 4},               // vld1.64 {d0}, [r5]
        {0xF425'084F, 2},               // vld2.16 {d0, d1}, [r5]
        {0xF4A5'040F, 2},               // vld1.16 {d0[0]}, [r5]
        {0xF4A5'0C8F, 4},               // vld1.32 {d0[]}, [r5]
        {0xF405'0A0F, 1, true},         // vst1.8 {d0, d1}, [r5]
        {0xF405'0A8F, 4, true},         // vst1.32 {d0, d1}, [r5]
    }};
    struct Kind {
        std::uint32_t section;  // the lower half of its entry
        bool strict;
    };
    constexpr std::array<Kind, 5> kKinds = {{
        {0x0C02, true},   // strongly ordered
        {0x0C06, true},   // a device that cores share
        {0x2C02, true},   // one that they do not
        {0x1C02, false},  // normal memory, not cached
        {0x1C0E, false},  // and cached
    }};
    constexpr std::uint32_t kCode = 0x400;
    constexpr std::uint32_t kAborted = 0x88;
    constexpr std::uint32_t kData = 0x8FF0;  // and on the next page
    constexpr std::uint32_t kAtDevice = 0x0060'0000;
    for (const bool all : {false, true}) {  // SCTLR.A
        Rig rig;
        load_with_memory(rig, kAborted, all ? 2 : 0);
        for (std::uint32_t n = 0; n < kKinds.size(); n++)
            rig.load(0x4004 + 4 * n, {kKinds[n].section});
        rig.load(0x4000 + 4 * (kAtDevice >> 20), {kDevice | 0x0C06});
        for (std::size_t n = 0; n < kCases.size(); n++) {
            const auto at = static_cast<std::uint32_t>(kCode + 8 * n);
            rig.load(at, {kCases[n].word, b(at + 4, at + 4)});
        }
        CHECK(rig.core.run(20).cycles == 20 && rig.core.pc() == kStarted);
        const std::uint32_t before = rig.core.cpsr();
        const auto run = [&](std::size_t n, std::uint32_t address) {  // whether it came to an abort
            const auto at = static_cast<std::uint32_t>(kCode + 8 * n);
            rig.core.set_cpsr(before);
            rig.core.set_reg(0, 0x0123'4567);
            rig.core.set_reg(5, address);
            rig.core.set_reg(15, at);
            rig.core.run(6);
            CHECK(!rig.diag.stopped() && (rig.core.pc() == kAborted || rig.core.pc() == at + 4));
            if (rig.core.pc() != kAborted)
                return false;
            CHECK(rig.mode() == kAbt && rig.core.reg(14) == at + 8 && rig.core.reg(11) == address);
            CHECK((rig.core.reg(10) & 0xC0F) == (kCases[n].stores ? 0x801u : 0x001u));
            return true;
        };

        const auto data = rig.ram->bytes().subspan(kData, 0x30);
        for (std::uint32_t kind = 0; kind < kKinds.size(); kind++) {
            for (std::size_t n = 0; n < kCases.size(); n++) {
                const Case& c = kCases[n];
                for (std::uint32_t off = 0; off < 0x20; off++) {
                    const std::uint8_t before_it = c.stores ? 0xA5 : 0x5A;  // the stores bring what the loads have read
                    std::ranges::fill(data, before_it);
                    const bool aborted = run(n, (kind + 1) << 20 | (kData + off));
                    const bool fine = off % c.multiple == 0 || !(all || kKinds[kind].strict || c.always);
                    const bool same = std::ranges::all_of(data, [&](std::uint8_t byte) { return byte == before_it; });
                    if (aborted == fine || same != (aborted || !c.stores)) {
                        throw TestFailure(std::format("{:08X} at +{:X} of kind {}, SCTLR.A {}: {}", c.word, off, kind,
                                                      all, aborted ? "an abort" : "none"));
                    }
                }
            }
        }
        CHECK(run(0, kAtDevice + 0x21) && run(4, kAtDevice + 0x12) &&
              rig.dev->calls.empty());  // it hears nothing of it
        CHECK(!run(3, kAtDevice + 0x21) && !run(4, kAtDevice + 0x10) && rig.dev->calls.size() == 2);
    }
}

// What a core tells the others about, and what it keeps to itself.
TEST(arm_shared_maintenance_reported) {
    using What = ArmMaintenance::What;
    struct Case {
        const char* name = nullptr;
        std::uint32_t operation = 0;
        bool reported = false;
        What what{};
        std::optional<Addr> line;
    };
    const Case cases[] = {
        {"ICIALLU", kIciallu, false, What::Code, {}},
        {"ICIALLUIS", kIcialluis, true, What::Code, {}},
        {"ICIMVAU", kIcimvau, true, What::Code, Addr{0x9020}},
        {"TLBIALLIS", mcr(15, 0, 1, 8, 3, 0), true, What::Translations, {}},
        {"TLBIMVAIS", mcr(15, 0, 1, 8, 3, 1), true, What::Translations, Addr{0x9000}},
        {"TLBIASIDIS", mcr(15, 0, 1, 8, 3, 2), true, What::Translations, {}},
        {"TLBIMVAAIS", mcr(15, 0, 1, 8, 3, 3), true, What::Translations, Addr{0x9000}},
        {"ITLBIALL", mcr(15, 0, 1, 8, 5, 0), false, What::Translations, {}},
        {"DTLBIMVA", mcr(15, 0, 1, 8, 6, 1), false, What::Translations, {}},
        {"TLBIALL", mcr(15, 0, 1, 8, 7, 0), false, What::Translations, {}},
        {"TLBIMVAA", mcr(15, 0, 1, 8, 7, 3), false, What::Translations, {}},
        {"BPIALL", mcr(15, 0, 1, 7, 5, 6), false, What::Code, {}},
        {"BPIALLIS", mcr(15, 0, 1, 7, 1, 6), false, What::Code, {}},
        {"DCCMVAC", mcr(15, 0, 1, 7, 10, 1), false, What::Code, {}},
        {"DCCIMVAC", mcr(15, 0, 1, 7, 14, 1), false, What::Code, {}},
    };
    for (const Case& c : cases) {
        Rig rig;
        rig.load(0, {c.operation, add_imm(3, 3, 1), b(8, 8)});
        rig.core.set_reg(1, 0x9034);
        std::vector<ArmMaintenance> told;
        std::uint32_t r3 = 99;
        rig.core.on_shared_maintenance = [&](const ArmMaintenance& m) {
            told.push_back(m);
            r3 = rig.core.reg(3);
        };
        const RunResult r = rig.core.run(10);
        const bool right =
            c.reported ? told.size() == 1 && told[0].what == c.what && told[0].line == c.line && r3 == 0 : told.empty();
        if (!right || r.cycles != 10 || rig.core.reg(3) != 1 || rig.diag.stopped())
            throw TestFailure(std::string(c.name) + ": told " + std::to_string(told.size()) + " times");
    }

    // Two cores on one RAM: what one invalidates, the other drops.
    for (const std::uint32_t operation : {kIcimvau, kIcialluis}) {
        Rig rig;
        ArmCore other(1, rig.bus, rig.diag);
        other.map_ram(0, rig.ram->bytes().data(), kRamSize);
        rig.core.on_shared_maintenance = [&](const ArmMaintenance& m) { other.apply(m); };
        rig.load(0, {bl(0, 0x9000), b(4, 0)});
        rig.load(0x100, {operation, b(0x104, 0x104)});
        rig.load(0x9000, {mov_imm(0, 1), bx(14)});
        CHECK(other.run(8).cycles == 8 && other.reg(0) == 1);
        rig.load(0x9000, {mov_imm(0, 2)});
        CHECK(other.run(4).cycles == 4 && other.reg(0) == 1);  // nobody has told it yet
        rig.core.set_reg(1, 0x9000);
        rig.core.set_reg(15, 0x100);
        CHECK(rig.core.run(1).cycles == 1);
        CHECK(other.run(4).cycles == 4 && other.reg(0) == 2);
    }

    // The line is a physical address, found with the guest's own page tables; when
    // there is no translation everything goes, and the guest takes no exception.
    Rig rig;
    rig.load(0x8000, {0x00000402});  // 0x000xxxxx -> 0x000xxxxx: section, PL1 read/write, accessed
    rig.load(0xA000, {0x00000402});  // 0x800xxxxx -> 0x000xxxxx
    rig.load(0, {
                    movw(0, 0x8000),         // 00: movw r0, #0x8000
                    mcr(15, 0, 0, 2, 0, 0),  // 04: mcr p15, 0, r0, c2, c0, 0   (TTBR0)
                    mov_imm(0, 1),           // 08: mov r0, #1
                    mcr(15, 0, 0, 3, 0, 0),  // 0C: mcr p15, 0, r0, c3, c0, 0   (DACR)
                    movt(0, 0x2000),         // 10: movt r0, #0x2000
                    mcr(15, 0, 0, 1, 0, 0),  // 14: mcr p15, 0, r0, c1, c0, 0   (SCTLR: AFE, M)
                    kIcimvau,                // 18: mcr p15, 0, r1, c7, c5, 1
                    movt(1, 0x9000),         // 1C: movt r1, #0x9000            (not mapped)
                    kIcimvau,                // 20: mcr p15, 0, r1, c7, c5, 1
                    b(0x24, 0x24),           // 24: b .
                });
    rig.core.set_reg(1, 0x80009044);
    std::vector<ArmMaintenance> told;
    rig.core.on_shared_maintenance = [&](const ArmMaintenance& m) { told.push_back(m); };
    CHECK(rig.core.run(20).cycles == 20 && rig.core.pc() == 0x24 && !rig.traced("exception"));
    CHECK(told.size() == 2 && told[0].line == Addr{0x9040} && !told[1].line);

    // What the receiver throws comes out of run.
    Rig bad;
    bad.load(0, {kIcialluis, b(4, 4)});
    bad.core.on_shared_maintenance = [](const ArmMaintenance&) { throw std::runtime_error("receiver"); };
    CHECK(throws<std::runtime_error>([&] { bad.core.run(5); }));
}

// The checking mode: nothing translated is kept from one run to the next.
TEST(arm_fresh_mode) {
    for (const bool fresh : {false, true}) {
        Rig rig;
        rig.core.set_fresh(fresh);
        rig.load(0, {bl(0, 0x9000), b(4, 0)});
        rig.load(0x9000, {mov_imm(0, 1), bx(14)});
        CHECK(rig.core.run(4).cycles == 4 && rig.core.reg(0) == 1);
        rig.load(0x9000, {mov_imm(0, 2)});
        CHECK(rig.core.run(4).cycles == 4 && rig.core.reg(0) == (fresh ? 2u : 1u));

        // A page-table entry changed by the host, with no TLB invalidate.
        Rig map;
        map.core.set_fresh(fresh);
        map.load(0x8000, {0x00000402, 0x0000C001});  // 0x000xxxxx: section; 0x001xxxxx: page table at 0xC000
        map.load(0xC000, {0x00009012});              // 0x00100xxx -> 0x00009xxx: small page
        map.load(0x9000, {0x1111});
        map.load(0xA000, {0x2222});
        map.load(0, {
                        movw(0, 0x8000),         // 00: movw r0, #0x8000
                        mcr(15, 0, 0, 2, 0, 0),  // 04: mcr p15, 0, r0, c2, c0, 0   (TTBR0)
                        mov_imm(0, 1),           // 08: mov r0, #1
                        mcr(15, 0, 0, 3, 0, 0),  // 0C: mcr p15, 0, r0, c3, c0, 0   (DACR)
                        movt(0, 0x2000),         // 10: movt r0, #0x2000
                        mcr(15, 0, 0, 1, 0, 0),  // 14: mcr p15, 0, r0, c1, c0, 0   (SCTLR: AFE, M)
                        ldr(2, 1, 0),            // 18: ldr r2, [r1]
                        ldr(3, 1, 0),            // 1C: ldr r3, [r1]
                        b(0x20, 0x20),           // 20: b .
                    });
        map.core.set_reg(1, 0x00100000);
        CHECK(map.core.run(7).cycles == 7 && map.core.reg(2) == 0x1111);
        map.load(0xC000, {0x0000A012});
        CHECK(map.core.run(1).cycles == 1 && map.core.reg(3) == (fresh ? 0x2222u : 0x1111u));
    }
}

// Coordinates the translator's ARM model would accept only because of a catch-all
// definition, and that a Cortex-A9 does not define (or that are not modelled): an
// access stops the run for a person to look at. Nothing is ignored or read as zero
// because nobody modelled it.
TEST(arm_unmodelled_sysreg_stops) {
    struct Case {
        const char* what;  // as the report names it
        bool read;
        unsigned opc1, crn, crm, opc2;
    };
    const Case stops[] = {
        {"p15, 0, c7, c15, 0", false, 0, 7, 15, 0},  // no cache operation there
        {"p15, 0, c7, c15, 0", true, 0, 7, 15, 0},   // nor anything to read (the wildcard is write-only)
        {"p15, 0, c7, c5, 3", false, 0, 7, 5, 3},    // between ICIMVAU and ISB: nothing
        {"p15, 0, c3, c1, 0", true, 0, 3, 1, 0},     // not DACR
        {"p15, 1, c3, c0, 0", false, 1, 3, 0, 0},    // not DACR
        {"p15, 0, c10, c0, 1", true, 0, 10, 0, 1},   // beside the TLB lockdown register: nothing
        {"p15, 1, c10, c4, 2", false, 1, 10, 4, 2},  // nothing
        {"p15, 0, c11, c0, 1", true, 0, 11, 0, 1},   // between the preload engine's: nothing
        {"p15, 0, c11, c1, 2", false, 0, 11, 1, 2},  // nothing
    };
    for (const Case& c : stops) {
        Rig rig;
        rig.load(0, {
                        b(0, 0x100),  // 000: b 0x100
                        b(4, 4),      // 004: b .   (undefined instruction)
                    });
        rig.load(0x100, {
                            mov_imm(1, 0x5A),                                   // 100: mov r1, #0x5A
                            c.read ? mrc(15, c.opc1, 1, c.crn, c.crm, c.opc2)   // 104: mrc p15, ..., r1, ...
                                   : mcr(15, c.opc1, 1, c.crn, c.crm, c.opc2),  //   or mcr p15, ..., r1, ...
                            mov_imm(9, 0x99),                                   // 108: mov r9, #0x99   (must not run)
                            b(0x10C, 0x10C),                                    // 10C: b .
                        });
        RunResult r = rig.core.run(100);
        if (!(r.reason == StopReason::Fault && r.cycles == 2 && rig.diag.stopped() &&
              rig.diag.report().kind == "unmodelled system register" && rig.diag.report().pc == 0x104 &&
              rig.said(c.what) && rig.said(c.read ? "read" : "write") && rig.said("core 0") && rig.core.pc() == 0x104 &&
              rig.mode() == kSvcMode && rig.core.reg(9) == 0 && rig.core.reg(1) == 0x5A &&
              rig.core.instructions() == 2)) {
            throw TestFailure(std::string("no stop for ") + c.what + ": " + rig.diag.report().kind + " " +
                              rig.diag.report().detail);
        }
        r = rig.core.run(100);
        CHECK(r.cycles == 0 && r.reason == StopReason::Fault);
        CHECK(throws<std::logic_error>([&] { rig.core.sysreg(15, c.opc1, c.crn, c.crm, c.opc2, true); }));
    }

    // What the processor does define in the same ranges still works.
    Rig rig;
    rig.load(0, {
                    b(0, 0x100),  // 000: b 0x100
                    b(4, 4),      // 004: b .   (undefined instruction)
                });
    rig.load(0x100,
             {
                 mov_imm(0, 5),            // 100: mov r0, #5
                 mcr(15, 0, 0, 3, 0, 0),   // 104: mcr p15, 0, r0, c3, c0, 0   (DACR)
                 mrc(15, 0, 1, 3, 0, 0),   // 108: mrc p15, 0, r1, c3, c0, 0
                 mcr(15, 0, 0, 7, 5, 4),   // 10C: mcr p15, 0, r0, c7, c5, 4   (ISB)
                 mcr(15, 0, 0, 7, 10, 4),  // 110: mcr p15, 0, r0, c7, c10, 4  (DSB)
                 mcr(15, 0, 0, 7, 10, 5),  // 114: mcr p15, 0, r0, c7, c10, 5  (DMB)
                 mcr(15, 0, 0, 7, 1, 0),   // 118: mcr p15, 0, r0, c7, c1, 0   (ICIALLUIS)
                 mcr(15, 0, 0, 7, 1, 6),   // 11C: mcr p15, 0, r0, c7, c1, 6   (BPIALLIS)
                 mcr(15, 0, 0, 7, 5, 1),   // 120: mcr p15, 0, r0, c7, c5, 1   (ICIMVAU)
                 mcr(15, 0, 0, 7, 5, 7),   // 124: mcr p15, 0, r0, c7, c5, 7   (BPIMVA)
                 mcr(15, 0, 0, 7, 6, 1),   // 128: mcr p15, 0, r0, c7, c6, 1   (DCIMVAC)
                 mcr(15, 0, 0, 7, 10, 1),  // 12C: mcr p15, 0, r0, c7, c10, 1  (DCCMVAC)
                 mcr(15, 0, 0, 7, 11, 1),  // 130: mcr p15, 0, r0, c7, c11, 1  (DCCMVAU)
                 mcr(15, 0, 0, 7, 14, 1),  // 134: mcr p15, 0, r0, c7, c14, 1  (DCCIMVAC)
                 mcr(15, 0, 0, 7, 8, 1),   // 138: mcr p15, 0, r0, c7, c8, 1   (ATS1CPW)
                 mrc(15, 0, 2, 0, 0, 4),   // 13C: mrc p15, 0, r2, c0, c0, 4   (no register: reads as MIDR)
                 mov_imm(3, 0x5A),         // 140: mov r3, #0x5A
                 mrc(15, 0, 3, 0, 3, 1),   // 144: mrc p15, 0, r3, c0, c3, 1   (reserved ID space: reads as zero)
                 mov_imm(4, 1),            // 148: mov r4, #1
                 mcr(15, 0, 4, 11, 1, 0),  // 14C: mcr p15, 0, r4, c11, c1, 0  (PLEUAR)
                 mrc(15, 0, 5, 11, 1, 0),  // 150: mrc p15, 0, r5, c11, c1, 0
                 mrc(15, 5, 6, 15, 5, 2),  // 154: mrc p15, 5, r6, c15, c5, 2  (the A9's TLB lockdown VA register)
                 mcr(15, 0, 0, 10, 0, 0),  // 158: mcr p15, 0, r0, c10, c0, 0  (TLB lockdown register)
                 mrc(15, 0, 7, 10, 0, 0),  // 15C: mrc p15, 0, r7, c10, c0, 0
                 b(0x160, 0x160),          // 160: b .
             });
    const RunResult r = rig.core.run(26);
    CHECK(r.cycles == 26 && r.reason == StopReason::Budget && !rig.diag.stopped());
    CHECK(rig.core.pc() == 0x160 && rig.mode() == kSvcMode);
    CHECK(rig.core.reg(1) == 5 && rig.core.reg(2) == 0x410FC090 && rig.core.reg(3) == 0 && rig.core.reg(5) == 1);
    CHECK(rig.core.reg(7) == 5 && rig.cp15(0, 10, 0, 0) == 5);
    CHECK(rig.cp15(0, 3, 0, 0) == 5 && rig.cp15(0, 0, 0, 4) == 0x410FC090 && rig.cp15(0, 0, 3, 1) == 0);
}

// What the unmodified kernel modules of 3.65 read and write (R, W) of coprocessors 14 and 15, by a
// survey of their code: none may be an undefined instruction or a stop. Most of the debug ones are
// touched only when a debugger on a PC asks for them.
struct KernelRegister {
    unsigned cp, opc1, crn, crm, opc2;
    const char* use;
};
const KernelRegister kKernelRegisters[] = {
    // debug: identification, status and control
    {14, 0, 0, 0, 0, "R"},
    {14, 0, 0, 1, 0, "R"},
    {14, 0, 0, 2, 2, "RW"},
    {14, 0, 0, 3, 2, "R"},
    {14, 0, 1, 0, 0, "R"},
    {14, 0, 2, 0, 0, "R"},
    {14, 0, 0, 7, 0, "R"},
    {14, 0, 0, 0, 2, "R"},
    {14, 0, 0, 5, 0, "R"},
    {14, 0, 0, 6, 0, "R"},
    {14, 0, 0, 8, 2, "R"},
    {14, 0, 0, 10, 0, "R"},
    {14, 0, 0, 11, 0, "R"},
    {14, 0, 1, 1, 4, "R"},
    {14, 0, 1, 2, 4, "R"},
    {14, 0, 1, 4, 4, "R"},
    {14, 0, 1, 5, 4, "R"},
    {14, 0, 7, 0, 4, "R"},
    {14, 0, 7, 2, 7, "R"},
    {14, 0, 7, 3, 7, "R"},
    {14, 0, 7, 4, 7, "R"},
    {14, 0, 7, 5, 7, "R"},
    {14, 0, 7, 6, 7, "R"},
    {14, 0, 7, 7, 7, "R"},
    {14, 0, 7, 8, 6, "R"},
    {14, 0, 7, 8, 7, "R"},
    {14, 0, 7, 9, 6, "RW"},
    {14, 0, 7, 12, 7, "R"},
    {14, 0, 7, 13, 6, "R"},
    {14, 0, 7, 13, 7, "R"},
    {14, 0, 7, 14, 6, "R"},
    {14, 0, 7, 14, 7, "R"},
    {14, 0, 7, 15, 7, "R"},
    // breakpoints 0-5, watchpoints 0-3
    {14, 0, 0, 0, 4, "RW"},
    {14, 0, 0, 1, 4, "RW"},
    {14, 0, 0, 2, 4, "RW"},
    {14, 0, 0, 3, 4, "RW"},
    {14, 0, 0, 4, 4, "RW"},
    {14, 0, 0, 5, 4, "RW"},
    {14, 0, 0, 0, 5, "RW"},
    {14, 0, 0, 1, 5, "RW"},
    {14, 0, 0, 2, 5, "RW"},
    {14, 0, 0, 3, 5, "RW"},
    {14, 0, 0, 4, 5, "RW"},
    {14, 0, 0, 5, 5, "RW"},
    {14, 0, 0, 0, 6, "RW"},
    {14, 0, 0, 1, 6, "RW"},
    {14, 0, 0, 2, 6, "RW"},
    {14, 0, 0, 3, 6, "RW"},
    {14, 0, 0, 0, 7, "RW"},
    {14, 0, 0, 1, 7, "RW"},
    {14, 0, 0, 2, 7, "RW"},
    {14, 0, 0, 3, 7, "RW"},
    // ThumbEE and Jazelle
    {14, 6, 0, 0, 0, "RW"},
    {14, 6, 1, 0, 0, "RW"},
    {14, 7, 0, 0, 0, "R"},
    {14, 7, 1, 0, 0, "RW"},
    {14, 7, 2, 0, 0, "RW"},
    {14, 7, 3, 0, 0, "RW"},
    // identification and control
    {15, 0, 0, 0, 0, "R"},
    {15, 0, 0, 0, 1, "R"},
    {15, 0, 0, 0, 2, "R"},
    {15, 0, 0, 0, 3, "R"},
    {15, 0, 0, 0, 5, "R"},
    {15, 0, 0, 1, 0, "R"},
    {15, 0, 0, 1, 1, "R"},
    {15, 0, 0, 1, 2, "R"},
    {15, 0, 0, 1, 4, "R"},
    {15, 0, 0, 1, 5, "R"},
    {15, 0, 0, 1, 6, "R"},
    {15, 0, 0, 1, 7, "R"},
    {15, 0, 0, 2, 0, "R"},
    {15, 0, 0, 2, 1, "R"},
    {15, 0, 0, 2, 2, "R"},
    {15, 0, 0, 2, 3, "R"},
    {15, 0, 0, 2, 4, "R"},
    {15, 1, 0, 0, 0, "R"},
    {15, 1, 0, 0, 1, "R"},
    {15, 1, 0, 0, 7, "R"},
    {15, 2, 0, 0, 0, "RW"},
    {15, 0, 1, 0, 1, "RW"},
    {15, 0, 1, 0, 2, "RW"},
    {15, 0, 1, 1, 2, "R"},
    {15, 0, 2, 0, 0, "RW"},
    {15, 0, 2, 0, 1, "RW"},
    {15, 0, 2, 0, 2, "RW"},
    {15, 0, 3, 0, 0, "RW"},
    {15, 0, 3, 0, 1, "W"},
    {15, 0, 3, 0, 2, "RW"},
    {15, 0, 5, 0, 0, "RW"},
    {15, 0, 5, 0, 1, "RW"},
    {15, 0, 5, 1, 0, "RW"},
    {15, 0, 5, 1, 1, "RW"},
    {15, 0, 6, 0, 0, "RW"},
    {15, 0, 6, 0, 2, "RW"},
    {15, 0, 7, 4, 0, "RW"},
    {15, 0, 10, 2, 0, "RW"},
    {15, 0, 10, 2, 1, "RW"},
    {15, 0, 12, 0, 0, "RW"},
    {15, 0, 12, 1, 0, "R"},
    {15, 0, 13, 0, 0, "R"},
    {15, 0, 13, 0, 1, "RW"},
    {15, 0, 13, 0, 2, "RW"},
    {15, 0, 13, 0, 3, "RW"},
    {15, 0, 13, 0, 4, "RW"},
    // performance monitor
    {15, 0, 9, 12, 0, "RW"},
    {15, 0, 9, 12, 1, "RW"},
    {15, 0, 9, 12, 2, "RW"},
    {15, 0, 9, 12, 3, "RW"},
    {15, 0, 9, 12, 4, "W"},
    {15, 0, 9, 12, 5, "RW"},
    {15, 0, 9, 13, 0, "RW"},
    {15, 0, 9, 13, 1, "RW"},
    {15, 0, 9, 13, 2, "RW"},
    {15, 0, 9, 14, 0, "RW"},
    {15, 0, 9, 14, 1, "RW"},
    {15, 0, 9, 14, 2, "RW"},
    // preload engine
    {15, 0, 11, 0, 0, "R"},
    {15, 0, 11, 0, 2, "R"},
    {15, 0, 11, 0, 4, "R"},
    {15, 0, 11, 1, 0, "RW"},
    {15, 0, 11, 1, 1, "RW"},
    {15, 0, 11, 2, 1, "W"},
    {15, 0, 11, 3, 0, "W"},
    {15, 0, 11, 3, 1, "W"},
    {15, 0, 11, 3, 2, "W"},
    // the Cortex-A9's own
    {15, 0, 15, 0, 0, "RW"},
    {15, 0, 15, 1, 0, "R"},
    {15, 4, 15, 0, 0, "R"},
};

constexpr std::uint32_t kCpsMon = 0xF1020016u, kCpsSvc = 0xF1020013u, kCpsUsr = 0xF1020010u;  // cps #mode

TEST(arm_kernel_registers_are_there) {
    std::string missing;
    for (const KernelRegister& k : kKernelRegisters) {
        for (const char* use = k.use; *use; use++) {
            Rig rig;
            // As the kernel does it: supervisor mode of the non-secure world.
            rig.load(0, {b(0, 0x100), b(4, 4)});
            // The boot code has given it the preload engine (NSACR.PLE).
            rig.load(0x100, {mov_imm(0, 0x801), mcr(15, 0, 0, 1, 1, 2), mrc(15, 0, 0, 1, 1, 0), orr_imm(0, 0, 0x31),
                             kCpsMon, mcr(15, 0, 0, 1, 1, 0), kCpsSvc, mov_imm(1, 0),
                             *use == 'R' ? mrc(k.cp, k.opc1, 1, k.crn, k.crm, k.opc2)
                                         : mcr(k.cp, k.opc1, 1, k.crn, k.crm, k.opc2),
                             b(0x124, 0x124)});
            rig.core.run(10);
            if (rig.diag.stopped() || rig.core.pc() != 0x124) {
                missing += std::string("\n  ") + *use + " p" + std::to_string(k.cp) + "," + std::to_string(k.opc1) +
                           ",c" + std::to_string(k.crn) + ",c" + std::to_string(k.crm) + "," + std::to_string(k.opc2) +
                           (rig.diag.stopped() ? " stops" : " is undefined");
            }
        }
    }
    if (!missing.empty())
        throw TestFailure("the kernel's code uses these:" + missing);
}

// The performance monitor. One instruction is one cycle (but see arm_clocks); sleep is none.
TEST(arm_performance_monitor) {
    constexpr std::uint32_t kPmcr = 0x4109'3000;
    const auto w = [](unsigned rt, unsigned crm, unsigned opc2) { return mcr(15, 0, rt, 9, crm, opc2); };
    const auto r = [](unsigned rt, unsigned crm, unsigned opc2) { return mrc(15, 0, rt, 9, crm, opc2); };
    constexpr std::uint32_t kNop = 0xE320F000u;
    {
        Rig rig;  // six counters that are stores of their own, and what is there of each register
        rig.load(0, {b(0, 0x100), b(4, 4)});
        rig.load(0x100, {
                            mov_imm(6, 0),
                            w(6, 12, 5),
                            add_imm(7, 6, 0x60),
                            w(7, 13, 2),
                            w(7, 13, 1),
                            add_imm(6, 6, 1),
                            0xE3560006u /* cmp r6, #6 */,
                            0x1AFFFFF8u /* bne 104 */,
                            mov_imm(6, 3),
                            w(6, 12, 5),
                            r(0, 13, 2),
                            r(1, 13, 1),
                            r(2, 12, 5),
                            0xE3E03000u /* mvn r3, #0 */,
                            w(3, 12, 1),
                            r(3, 12, 1),
                            mov_imm(4, 0x12),
                            w(4, 12, 2),
                            r(4, 12, 1),
                            0xE3E05000u,
                            w(5, 14, 0),
                            r(5, 14, 0),
                            0xE3E08001u /* mvn r8, #1 */,
                            w(8, 12, 0),
                            r(8, 12, 0),
                            w(3, 14, 2),
                            r(9, 14, 1),
                            b(0x16C, 0x16C),
                        });
        rig.core.run(1 + 1 + 6 * 7 + 20);
        CHECK(!rig.diag.stopped() && rig.core.pc() == 0x16C);
        CHECK(rig.core.reg(0) == 0x63 && rig.core.reg(1) == 0x63 && rig.core.reg(2) == 3);
        CHECK(rig.core.reg(3) == 0x8000'003F && rig.core.reg(4) == 0x8000'002D && rig.core.reg(5) == 1);
        CHECK(rig.core.reg(8) == (kPmcr | 0x38) && rig.core.reg(9) == 0 && rig.cp15(0, 9, 12, 0) == (kPmcr | 0x38));
        rig.core.reset();
        CHECK(rig.cp15(0, 9, 12, 0) == kPmcr && rig.cp15(0, 9, 12, 1) == 0 && rig.cp15(0, 9, 12, 5) == 0 &&
              rig.cp15(0, 9, 13, 2) == 0);
    }
    const auto cycles = [&](std::uint32_t control, std::uint32_t start, unsigned step) {
        // From the instruction after the one that switches the counter on; a sleep in the middle.
        auto rig = std::make_unique<Rig>();
        rig->load(0, {b(0, 0x100), b(4, 4)});
        rig->load(0x100, {movw(0, start & 0xFFFF),
                          movt(0, start >> 16),
                          w(0, 13, 0),
                          movw(1, 0),
                          movt(1, 0x8000),
                          w(1, 12, 1),
                          mov_imm(2, control),
                          w(2, 12, 0),
                          r(3, 13, 0),
                          kNop,
                          kNop,
                          kWfi,
                          r(4, 13, 0),
                          mov_imm(5, 200),
                          0xE2555001u /* subs r5, #1 */,
                          0x1AFFFFFDu /* bne 138 */,
                          r(6, 13, 0),
                          r(7, 12, 3),
                          w(7, 12, 3),
                          r(8, 12, 3),
                          mov_imm(9, 0),
                          w(9, 12, 0),
                          r(9, 13, 0),
                          r(10, 13, 0),
                          b(0x160, 0x160)});
        for (unsigned n = 0; n < 2000 && rig->core.pc() != 0x160; n += step) {
            if (rig->core.halted())
                rig->core.set_irq(0, true);
            rig->core.run(step);
            rig->core.set_irq(0, false);
        }
        CHECK(!rig->diag.stopped() && rig->core.pc() == 0x160);
        return rig;
    };
    for (const unsigned step : {1000u, 7u, 1u}) {
        auto rig = cycles(1, 0, step);
        const std::uint32_t first = rig->core.reg(3);
        const std::uint32_t end = first + 4 + 402;
        CHECK(first == 1 && rig->core.reg(4) == first + 4 && rig->core.reg(6) == end && rig->core.reg(7) == 0);
        CHECK(rig->core.reg(9) == end + 5 && rig->core.reg(10) == rig->core.reg(9));  // stopped
        rig = cycles(1, 0xFFFF'FF00, step);                                           // over the top
        CHECK(rig->core.reg(6) == end - 0x100 && rig->core.reg(7) == 0x8000'0000 && rig->core.reg(8) == 0);
        rig = cycles(1 | 8, 5, step);  // one of 64
        CHECK(rig->core.reg(3) == 5 && rig->core.reg(6) == 5 + end / 64 && rig->core.reg(9) == 5 + (end + 5) / 64);
        rig = cycles(1 | 4, 77, step);  // set to zero by the control register
        CHECK(rig->core.reg(3) == 1);
    }
    {
        // By software: only a counter for that, that is on, while the monitor is.
        Rig rig;
        rig.load(0, {b(0, 0x100), b(4, 4)});
        rig.load(0x100, {mov_imm(0, 7), w(0, 12, 4),   mov_imm(1, 5), w(1, 12, 1),      w(0, 12, 4),    mov_imm(2, 1),
                         w(2, 12, 0),   mov_imm(3, 2), w(3, 12, 5),   mov_imm(3, 0x68), w(3, 13, 1),    mov_imm(3, 0),
                         w(3, 12, 5),   0xE3E03000u,   w(3, 13, 2),   w(0, 12, 4),      w(0, 12, 4),    r(4, 13, 2),
                         r(5, 12, 3),   mov_imm(3, 1), w(3, 12, 5),   r(6, 13, 2),      b(0x158, 0x158)});
        rig.core.run(23);
        CHECK(!rig.diag.stopped() && rig.core.pc() == 0x158 && rig.core.reg(4) == 1 && rig.core.reg(5) == 1 &&
              rig.core.reg(6) == 0);
    }
    for (const bool allowed : {false, true}) {
        // User mode has the counters when PMUSERENR says so, and never the interrupts.
        Rig rig;
        rig.load(0, {b(0, 0x100), b(4, 4)});
        rig.load(0x100,
                 {mov_imm(0, allowed), w(0, 14, 0), kCpsUsr, r(1, 14, 0), r(2, 12, 0), r(3, 14, 1), b(0x118, 0x118)});
        rig.core.run(6);
        CHECK(!rig.diag.stopped() && rig.core.reg(1) == (allowed ? 1u : 0u) &&
              rig.core.reg(2) == (allowed ? kPmcr : 0u));
        rig.core.run(4);
        CHECK(rig.core.pc() == 4 && rig.mode() == kUnd &&
              rig.traced(allowed ? "undefined instruction at 00000114" : "undefined instruction at 00000110"));
    }
}

// The monitor by itself: what is left over between two looks, and what happened before a counter was set.
TEST(arm_performance_monitor_alone) {
    ArmMonitor m;
    ArmCounts n;
    n.clocks = 1000;
    m.write(0xD0, 0, n);
    m.write(0xC1, 0x8000'0000, n);
    m.write(0xC0, 9, n);  // on, one of 64
    for (unsigned i = 0; i < 129; i++) {
        n.clocks++;
        (void)m.read(0xD0, n);  // looking loses nothing
    }
    CHECK(m.read(0xD0, n) == 2);
    n.clocks += 63;
    CHECK(m.read(0xD0, n) == 3);
    n.clocks += 40;
    m.write(0xC0, 1 | 4 | 8, n);  // from nothing again
    n.clocks += 63;
    CHECK(m.read(0xD0, n) == 0);
    n.clocks++;
    CHECK(m.read(0xD0, n) == 1);

    // A counter that is given another event begins with what comes now.
    n.exceptions = 50;
    n.interrupts = 20;
    m.write(0xC5, 4, n);
    m.write(0xC1, 1 << 4, n);
    m.write(0xD1, 0x09, n);
    n.exceptions += 3;
    CHECK(m.read(0xD2, n) == 3);
    m.write(0xD1, 0x93, n);
    n.exceptions += 5;
    n.interrupts += 2;
    CHECK(m.read(0xD2, n) == 5);
    m.write(0xC4, 0x3F, n);  // software moves only a counter for that
    CHECK(m.read(0xD2, n) == 5);
    m.write(0xD1, 0, n);
    m.write(0xD2, 0xFFFF'FFFF, n);
    m.write(0xC4, 0x10, n);
    CHECK(m.read(0xD2, n) == 0 && m.read(0xC3, n) == 1u << 4 && !m.needs_code());
    m.write(0xD1, 0x06, n);
    CHECK(m.needs_code());
    m.write(0xC2, 1 << 4, n);
    CHECK(!m.needs_code());
}

// What the code that runs does, by the counters that name it.
TEST(arm_performance_events) {
    const auto w = [](unsigned rt, unsigned crm, unsigned opc2) { return mcr(15, 0, rt, 9, crm, opc2); };
    const auto r = [](unsigned rt, unsigned crm, unsigned opc2) { return mrc(15, 0, rt, 9, crm, opc2); };
    struct Event {
        std::uint32_t code, expect;
    };
    const auto count = [&](std::uint32_t code, bool thumb_code, unsigned step) {
        Rig rig;
        rig.load(0, {b(0, 0x100), b(4, 4), kMovsPcLr, b(0xC, 0xC), b(0x10, 0x10), 0, kSubsPcLr4});
        // Counter 0 for the event, on; the code; off.
        rig.load(0x100, {mov_imm(0, 0x60F), mcr(15, 0, 0, 1, 0, 2), mov_imm(0, 0x101),
                         0xEEE80A10u,  // the floating-point unit on
                         mov_imm(0, code), w(0, 13, 1), mov_imm(0, 1), w(0, 12, 1), movw(1, 0x4000), movw(8, 0x201),
                         w(0, 12, 0), thumb_code ? bx(8) : b(0x12C, 0x300)});
        rig.load(0x300, {
                            0xE8910030u,  // 300: ldm r1, {r4, r5}       one load
                            str(4, 1, 0),
                            str(4, 1, 4),  // 304: two stores
                            0xE1912F9Fu,
                            0xE1813F92u,  // 30C: ldrex, strex           a load and a store
                            0xE1017092u,  // 314: swp r7, r2, [r1]       both
                            0xE3500000u,  // 318: cmp r0, #0
                            0x05914000u,  // 31C: ldreq                  skipped
                            0x0A000000u,  // 320: beq                    a branch not taken
                            0xEDD10B00u,  // 324: vldr d16, [r1]         a load
                            0xF57FF04Fu,
                            0xF57FF05Fu,
                            0xF57FF05Fu,
                            0xF57FF06Fu,              // 328: dsb, dmb, dmb, isb
                            kSvc,                     // 338: svc                    there and back
                            mcr(15, 0, 2, 13, 0, 1),  // 33C: CONTEXTIDR
                            0xEB00002Eu,              // 340: bl 400                 and bx lr
                            b(0x344, 0x380),
                        });
        rig.load(0x200, {
                            thumb(0x680C, 0xB500),           // 200: ldr r4, [r1]; push {lr}     a load, a store
                            thumb(0x2800, 0xD000),           // 204: cmp r0, #0; beq             not taken
                            thumb(0xB108, 0xBF08),           // 208: cbz r0 (not taken); it eq
                            thumb(0x680C, 0xF3BF),           // 20C: ldreq (skipped); dsb
                            thumb(0x8F4F, 0xF040),           // 210: (dsb); bne.w 0x21A
                            thumb(0x8001, 0xBF00),           // 214: (bne.w: target 0x218); nop
                            thumb(0x4700 | 9 << 3, 0xBF00),  // 218: bx r9
                        });
        rig.load(0x380, {mov_imm(3, 0), w(3, 12, 0), r(10, 13, 2), r(11, 12, 3), b(0x390, 0x390)});
        rig.load(0x400, {0xE1813F92u, bx(14)});  // a strex that stores nothing
        rig.core.set_reg(9, 0x380);
        rig.core.set_reg(13, 0x5000);
        for (unsigned n = 0; n < 200 && rig.core.pc() != 0x390; n += step)
            rig.core.run(step);
        if (rig.diag.stopped() || rig.core.pc() != 0x390 || rig.core.reg(11) != 0) {
            throw TestFailure("event " + std::to_string(code) +
                              ": the program did not end: " + rig.diag.report().detail);
        }
        return rig.core.reg(10);
    };
    // An isb counts as two instructions and as a branch that is taken, and a move of cp15 as no instruction.
    const Event arm[] = {{0x06, 4},  {0x07, 5},  {0x04, 7}, {0x72, 9}, {0x09, 1}, {0x0A, 1}, {0x0B, 1},
                         {0x0C, 6},  {0x0D, 5},  {0x12, 6}, {0x90, 1}, {0x91, 1}, {0x92, 2}, {0x93, 0},
                         {0x11, 24}, {0x68, 23}, {0x03, 0}, {0x00, 0}, {0xA0, 0}, {0x63, 1}, {0x64, 1},
                         {0x0F, 0},  {0x6E, 1},  {0x70, 6}, {0x71, 3}, {0x73, 1}, {0x74, 0}};
    const Event thumbs[] = {{0x06, 1}, {0x07, 1},  {0x04, 2}, {0x0C, 3}, {0x0D, 3}, {0x12, 5},
                            {0x91, 1}, {0x68, 12}, {0x72, 3}, {0x0F, 0}, {0x6E, 0}};
    std::string wrong;
    for (const unsigned step : {200u, 1u}) {
        for (const Event& e : arm) {
            if (const std::uint32_t n = count(e.code, false, step); n != e.expect) {
                wrong +=
                    " ARM " + std::to_string(e.code) + ": " + std::to_string(n) + " not " + std::to_string(e.expect);
            }
        }
        for (const Event& e : thumbs) {
            if (const std::uint32_t n = count(e.code, true, step); n != e.expect) {
                wrong +=
                    " Thumb " + std::to_string(e.code) + ": " + std::to_string(n) + " not " + std::to_string(e.expect);
            }
        }
    }
    if (!wrong.empty())
        throw TestFailure(wrong);
}

// Each as often as a dev kit counted it, in a loop of a thousand.
TEST(arm_performance_accesses) {
    struct Case {
        const char* what;
        std::vector<std::uint32_t> words;
        std::array<std::uint32_t, 6> expect;  // of kEvents
    };
    constexpr std::array<std::uint32_t, 6> kEvents = {0x04, 0x06, 0x07, 0x0F, 0x72, 0x6E};
    constexpr std::uint32_t kAdd1 = 0xE28A'9001;  // add r9, r10, #1
    constexpr std::uint32_t kAdd4 = 0xE28A'9004;  // add r9, r10, #4
    constexpr std::uint32_t kBl = 0xEB00'0000;    // to two words on
    const Case cases[] = {
        {"ldm r10, {r0-r6}", {0xE89A'007F}, {4, 1, 0, 0, 1, 0}},
        {"ldm r9, {r0, r1} at +4", {kAdd4, 0xE899'0003}, {2, 1, 0, 0, 1, 0}},
        {"ldm r9, {r0-r2} at +4", {kAdd4, 0xE899'0007}, {2, 1, 0, 0, 1, 0}},
        {"stm r10, {r0-r6}", {0xE88A'007F}, {4, 0, 1, 0, 1, 0}},
        {"ldrd r0, [r10]", {0xE1CA'00D0}, {1, 1, 0, 0, 1, 0}},
        {"ldrd r0, [r10, #4]", {0xE1CA'00D4}, {2, 1, 0, 0, 1, 0}},
        {"ldr r0, [r10, #1]", {0xE59A'0001}, {1, 1, 0, 1, 1, 0}},
        {"ldr r0, [r10, #5]", {0xE59A'0005}, {2, 1, 0, 1, 1, 0}},
        {"ldr r0, [r10, #30]", {0xE59A'001E}, {2, 1, 0, 1, 1, 0}},
        {"str r0, [r10, #30]", {0xE58A'001E}, {2, 0, 1, 1, 1, 0}},
        {"ldrh r0, [r10, #3]", {0xE1DA'00B3}, {1, 1, 0, 1, 1, 0}},
        {"ldrh r0, [r10, #7]", {0xE1DA'00B7}, {2, 1, 0, 1, 1, 0}},
        {"ldrsh r0, [r10, #1]", {0xE1DA'00F1}, {1, 1, 0, 1, 1, 0}},
        {"ldrsh r0, [r10, #2]", {0xE1DA'00F2}, {1, 1, 0, 0, 1, 0}},
        {"ldrb r0, [r10, #7]", {0xE5DA'0007}, {1, 1, 0, 0, 1, 0}},
        {"vldr d0, [r10, #4]", {0xED9A'0B01}, {2, 1, 0, 0, 1, 0}},
        {"vldm r10, {d0-d7}", {0xEC9A'0B10}, {8, 1, 0, 0, 1, 0}},
        {"vldm r9, {d0-d2} at +4", {kAdd4, 0xEC99'0B06}, {4, 1, 0, 0, 1, 0}},
        {"vldm r10, {s0-s2}", {0xEC9A'0A03}, {2, 1, 0, 0, 1, 0}},
        {"vld1.8 {d0}, [r9] at +1", {kAdd1, 0xF429'070F}, {2, 1, 0, 0, 1, 0}},
        {"vld1.8 {d0-d3}, [r9] at +1", {kAdd1, 0xF429'020F}, {5, 1, 0, 0, 1, 0}},
        {"vld1.16 {d0}, [r9] at +1", {kAdd1, 0xF429'074F}, {2, 1, 0, 0, 1, 0}},
        {"vld1.16 {d0[0]}, [r9] at +1", {kAdd1, 0xF4A9'040F}, {1, 1, 0, 0, 1, 0}},
        {"vld2.16 {d0-d1}, [r10]", {0xF42A'084F}, {2, 1, 0, 0, 1, 0}},
        {"vld4.8 {d0-d3}, [r10]", {0xF42A'000F}, {4, 1, 0, 0, 1, 0}},
        {"vst1.8 {d0-d3}, [r10]", {0xF40A'020F}, {4, 0, 1, 0, 1, 0}},
        {"ldrex; strex", {0xE19A'0F9F, 0xE18A'1F90}, {2, 1, 1, 0, 2, 0}},
        {"clrex; strex", {0xF57F'F01F, 0xE18A'1F90}, {0, 0, 1, 0, 1, 0}},
        {"pldw [r10]", {0xF59A'F000}, {0, 0, 0, 0, 0, 0}},
        // What is called is behind a branch over it.
        {"bx lr", {kBl, 0xEA00'0000, 0xE12F'FF1E}, {0, 0, 0, 0, 0, 1}},
        {"mov pc, lr", {kBl, 0xEA00'0000, 0xE1A0'F00E}, {0, 0, 0, 0, 0, 1}},
        {"bxne lr", {0xE150'0000 /* cmp r0, r0 */, 0x112F'FF1E}, {0, 0, 0, 0, 0, 0}},
        {"push {r4, lr}; pop {r4, pc}", {kBl, 0xEA00'0002, 0xE92D'4010, 0xE8BD'8010}, {2, 1, 1, 0, 2, 1}},
        {"push {lr}; ldr pc, [sp], #4", {kBl, 0xEA00'0002, 0xE52D'E004, 0xE49D'F004}, {2, 1, 1, 0, 2, 1}},
        {"ldr pc, [r10]", {0xE28F'8004 /* add r8, pc, #4 */, 0xE58A'8000, 0xE59A'F000}, {2, 1, 1, 0, 2, 0}},
    };
    const auto w = [](unsigned rt, unsigned crm, unsigned opc2) { return mcr(15, 0, rt, 9, crm, opc2); };
    std::string wrong;
    for (const Case& c : cases) {
        for (std::size_t e = 0; e < kEvents.size(); e++) {
            Rig rig;
            load_with_memory(rig, 0x200);
            rig.load(kStarted, {mov_imm(0, kEvents[e]), w(0, 13, 1), mov_imm(0, 1), w(0, 12, 1), w(0, 12, 0)});
            std::uint32_t at = kStarted + 20;
            for (const std::uint32_t word : c.words) {
                rig.load(at, {word});
                at += 4;
            }
            rig.load(at, {mov_imm(3, 0), w(3, 12, 0), mrc(15, 0, 11, 9, 13, 2), b(at + 12, at + 12)});
            rig.core.set_reg(10, 0x5000);
            rig.core.set_reg(13, 0x6000);
            rig.core.run(100);
            if (rig.diag.stopped() || rig.core.pc() != at + 12)
                throw TestFailure(std::string(c.what) + ": the program did not end: " + rig.diag.report().detail);
            if (rig.core.reg(11) != c.expect[e]) {
                wrong += std::string("\n  ") + c.what + ", event " + std::to_string(kEvents[e]) + ": " +
                         std::to_string(rig.core.reg(11)) + " not " + std::to_string(c.expect[e]);
            }
        }
    }
    if (!wrong.empty())
        throw TestFailure(wrong);
}

// A load from a device counts once, also where the core meets it for the first time and has to begin it anew.
TEST(arm_performance_device) {
    const auto w = [](unsigned rt, unsigned crm, unsigned opc2) { return mcr(15, 0, rt, 9, crm, opc2); };
    for (const std::uint32_t event : {0x04u, 0x06u, 0x68u, 0x72u}) {
        for (const unsigned step : {100u, 1u}) {
            Rig rig;
            rig.load(0, {b(0, 0x100), b(4, 4)});
            rig.load(0x100, {mov_imm(0, event), w(0, 13, 1), mov_imm(0, 1), w(0, 12, 1), w(0, 12, 0)});
            // 114: ldrb r2, [r1, #0x21]; nop; ldrb r3, [r1, #0x21]; ldr r4, [r5]; and all three times
            rig.load(0x114, {0xE5D1'2021, 0xE320'F000, 0xE5D1'3021, 0xE595'4000, 0xE257'7001 /* subs r7, r7, #1 */,
                             0x1AFF'FFF9 /* bne 114 */, mov_imm(0, 0), w(0, 12, 0), mrc(15, 0, 11, 9, 13, 2),
                             b(0x138, 0x138)});
            rig.core.set_reg(1, kDevice);
            rig.core.set_reg(5, 0x5000);
            rig.core.set_reg(7, 3);
            for (unsigned n = 0; n < 100 && rig.core.pc() != 0x138; n += step)
                rig.core.run(step);
            const std::uint32_t expect = event == 0x68 ? 3 * 6 + 1 : 9;
            if (rig.diag.stopped() || rig.core.pc() != 0x138 || rig.core.reg(11) != expect) {
                throw TestFailure("event " + std::to_string(event) + ", " + std::to_string(step) +
                                  " at a time: " + std::to_string(rig.core.reg(11)));
            }
        }
    }
}

// What an instruction counts for whether its condition holds or not, as a dev kit counted it.
TEST(arm_performance_groups) {
    struct Case {
        const char* what = nullptr;
        std::uint32_t code = 0;
        ArmCode written{};
        std::uint64_t instructions = 0, main = 0, second = 0;  // the pipes: in halves of an operation
        std::uint64_t memory = 0, floats = 0, vectors = 0, branches = 0;
    };
    constexpr ArmCode kArm = ArmCode::Arm;
    constexpr ArmCode kT16 = ArmCode::Thumb16;
    constexpr ArmCode kT32 = ArmCode::Thumb32;
    const Case cases[] = {
        {"nop", 0xE320'F000, kArm, 1, 2, 0},
        {"sev", 0xE320'F004, kArm, 1, 2, 0},
        {"pldw [r10]", 0xF59A'F000, kArm, 1, 2, 0},
        {"clrex", 0xF57F'F01F, kArm, 1, 2, 0},
        {"dsb", 0xF57F'F04F, kArm, 1, 0, 0},
        {"isb", 0xF57F'F06F, kArm, 2, 2, 0},
        {"mrc p15, 0, r0, c13, c0, 2", 0xEE1D'0F50, kArm, 0, 2, 0},
        {"msr cpsr_f, r0", 0xE128'F000, kArm, 1, 1, 1},
        {"subs r0, r1, r2", 0xE051'0002, kArm, 1, 1, 1},
        {"movw r0, #0x1234", 0xE301'0234, kArm, 1, 1, 1},
        {"add r0, r1, r2, lsl #3", 0xE081'0182, kArm, 1, 1, 1},
        {"mov r0, r1, lsl r2", 0xE1A0'0211, kArm, 1, 1, 1},
        {"movs r0, r1, lsl r2", 0xE1B0'0211, kArm, 1, 1, 1},
        {"add r0, r1, r2, lsl r3", 0xE081'0312, kArm, 1, 4, 0},
        {"cmp r1, r2, lsl r3", 0xE151'0312, kArm, 1, 4, 0},
        {"uxtb r0, r1", 0xE6EF'0071, kArm, 1, 1, 1},
        {"uxtab r0, r1, r2", 0xE6E1'0072, kArm, 1, 2, 2},
        {"sxtah r0, r1, r2", 0xE6B1'0072, kArm, 1, 2, 2},
        {"bfi r0, r1, #3, #5", 0xE7C7'0191, kArm, 1, 1, 1},
        {"rev r0, r1", 0xE6BF'0F31, kArm, 1, 1, 1},
        {"sel r0, r1, r2", 0xE681'0FB2, kArm, 1, 1, 1},
        {"uadd8 r0, r1, r2", 0xE651'0F92, kArm, 1, 1, 1},
        {"qdadd r0, r1, r2", 0xE142'0051, kArm, 1, 1, 1},
        {"usat r0, #8, r1", 0xE6E8'0011, kArm, 1, 1, 1},
        {"muls r0, r1, r2", 0xE010'0291, kArm, 1, 4, 0},
        {"mls r0, r1, r2, r3", 0xE060'3291, kArm, 1, 4, 3},
        {"smmul r0, r1, r2", 0xE750'F211, kArm, 1, 4, 0},
        {"smmla r0, r1, r2, r3", 0xE750'3211, kArm, 1, 4, 3},
        {"smulbb r0, r1, r2", 0xE160'0281, kArm, 1, 2, 0},
        {"smlabb r0, r1, r2, r3", 0xE100'3281, kArm, 1, 2, 2},
        {"smulwb r0, r1, r2", 0xE120'02A1, kArm, 1, 2, 0},
        {"smlawb r0, r1, r2, r3", 0xE120'3281, kArm, 1, 2, 2},
        {"smuad r0, r1, r2", 0xE700'F211, kArm, 1, 2, 0},
        {"smlad r0, r1, r2, r3", 0xE700'3211, kArm, 1, 2, 2},
        {"usad8 r0, r1, r2", 0xE780'F211, kArm, 1, 2, 0},
        {"usada8 r0, r1, r2, r3", 0xE780'3211, kArm, 1, 2, 2},
        {"smull r0, r3, r1, r2", 0xE0C3'0291, kArm, 1, 4, 4},
        {"umlal r0, r3, r1, r2", 0xE0A3'0291, kArm, 1, 6, 2},
        {"umaal r0, r3, r1, r2", 0xE043'0291, kArm, 1, 6, 2},
        {"smlalbb r0, r3, r1, r2", 0xE143'0281, kArm, 1, 6, 2},
        {"smlald r0, r3, r1, r2", 0xE743'0211, kArm, 1, 6, 2},
        {"ldr r0, [r10, r12, lsl #2]", 0xE79A'010C, kArm, 1, 0, 0, 1},
        {"ldrne r1, [r10], #4", 0x149A'1004, kArm, 1, 1, 1, 1},
        {"str r0, [r10, #0]!", 0xE5AA'0000, kArm, 1, 1, 1, 1},
        {"ldrt r0, [r10]", 0xE4BA'0000, kArm, 1, 1, 1, 1},
        {"ldm r9!, {r0-r3}", 0xE8B9'000F, kArm, 1, 1, 1, 1},
        {"ldrd r0, [r10]", 0xE1CA'00D0, kArm, 1, 0, 0, 1},
        {"strex r1, r0, [r10]", 0xE18A'1F90, kArm, 1, 0, 0, 1},
        {"vldr d0, [r10]", 0xED9A'0B00, kArm, 1, 0, 0, 1, 1},
        {"vstm r9!, {d0-d1}", 0xECA9'0B04, kArm, 1, 1, 1, 1, 1},
        {"vaddne.f32 s0, s1, s2", 0x1E30'0A81, kArm, 1, 0, 0, 0, 1},
        {"vmrs apsr_nzcv, fpscr", 0xEEF1'FA10, kArm, 1, 0, 0, 0, 1},
        {"vadd.f32 q12, q8, q9", 0xF240'8DE2, kArm, 1, 0, 0, 0, 0, 1},
        {"vld1.8 {d0-d3}, [r10]", 0xF42A'020F, kArm, 1, 0, 0, 1, 0, 1},
        {"vld1.8 {d0-d1}, [r9], r12", 0xF429'0A0C, kArm, 1, 1, 1, 1, 0, 1},
        {"b", 0xEA00'0006, kArm, 1, 0, 0, 0, 0, 0, 1},
        {"bne", 0x1A00'0005, kArm, 1, 0, 0, 0, 0, 0, 1},
        {"blne", 0x1B00'0005, kArm, 1, 1, 1, 0, 0, 0, 1},
        {"blxne r8", 0x112F'FF38, kArm, 1, 1, 1, 0, 0, 0, 1},
        {"bx lr", 0xE12F'FF1E, kArm, 1, 1, 1, 0, 0, 0, 1},
        {"add pc, pc, #24", 0xE28F'F018, kArm, 1, 1, 1, 0, 0, 0, 1},
        {"ldr pc, [r10]", 0xE59A'F000, kArm, 1, 0, 0, 1, 0, 0, 1},
        {"pop {r4, pc}", 0xE8BD'8010, kArm, 1, 1, 1, 1, 0, 0, 1},
        // The same in Thumb code.
        {"muls r0, r1", 0x4348, kT16, 1, 4, 0},
        {"pop {r4, pc}", 0xBD10, kT16, 1, 1, 1, 1, 0, 0, 1},
        {"bx lr", 0x4770, kT16, 1, 1, 1, 0, 0, 0, 1},
        {"uxtab r0, r1, r2", 0xFA51'F082, kT32, 1, 2, 2},
        {"lsl.w r0, r1, r2", 0xFA01'F002, kT32, 1, 1, 1},
        {"mla r0, r1, r2, r3", 0xFB01'3002, kT32, 1, 4, 3},
        {"smulwb r0, r1, r2", 0xFB31'F002, kT32, 1, 2, 0},
        {"usada8 r0, r1, r2, r3", 0xFB71'3002, kT32, 1, 2, 2},
        {"isb", 0xF3BF'8F6F, kT32, 2, 2, 0},
    };
    std::string wrong;
    for (const Case& c : cases) {
        ArmGroups groups{};
        groups[static_cast<std::size_t>(arm_group({.code = c.code, .written = c.written, .address = 0x1000}))] = 2;
        const ArmGroupCounts n = arm_group_counts(groups);
        if (n.instructions != 2 * c.instructions || n.main != c.main || n.second != c.second ||
            n.memory != 2 * c.memory || n.floats != 2 * c.floats || n.vectors != 2 * c.vectors ||
            n.branches != 2 * c.branches)
            wrong += std::string("\n  ") + c.what;
    }
    if (!wrong.empty())
        throw TestFailure("counted otherwise:" + wrong);
}

// A counter that would not count what it says stops the run when it is to run, not before.
TEST(arm_performance_refusals) {
    const auto w = [](unsigned rt, unsigned crm, unsigned opc2) { return mcr(15, 0, rt, 9, crm, opc2); };
    struct Case {
        const char* what;
        std::vector<std::uint32_t> words;
    };
    const Case cases[] = {
        {"p15, 0, c9, c12, 0: the performance monitor is to count event 0x08",
         {mov_imm(0, 0x08), w(0, 13, 1), mov_imm(1, 1), w(1, 12, 1), w(1, 12, 0)}},
        {"p15, 0, c9, c12, 1: the performance monitor is to count event 0x75",
         {mov_imm(0, 0x75), w(0, 13, 1), mov_imm(1, 1), w(1, 12, 0), w(1, 12, 1)}},
        {"p15, 0, c9, c14, 1: an overflow", {mov_imm(0, 1), w(0, 12, 0), w(0, 12, 1), w(0, 12, 5), w(0, 14, 1)}},
        {"p15, 0, c9, c13, 2: the performance monitor has no counter 6",
         {mov_imm(0, 6), w(0, 12, 5), mov_imm(1, 1), mov_imm(1, 1), w(0, 13, 2)}},
    };
    for (const Case& c : cases) {
        Rig rig;
        rig.load(0, {b(0, 0x100), b(4, 4)});
        for (std::size_t n = 0; n < c.words.size(); n++)
            rig.load(static_cast<std::uint32_t>(0x100 + 4 * n), {c.words[n]});
        rig.load(0x114, {mov_imm(9, 9), b(0x118, 0x118)});
        const RunResult r = rig.core.run(50);
        if (r.reason != StopReason::Fault || rig.diag.report().kind != "unmodelled system register" ||
            !rig.said(c.what) || rig.diag.report().pc != 0x110 || rig.core.pc() != 0x110 || rig.core.reg(9) != 0 ||
            r.cycles != 5)
            throw TestFailure(std::string("no stop for ") + c.what + ": " + rig.diag.report().detail);
    }
}

// Breakpoints and watchpoints as a kernel uses them: DBGDSCR.MDBGen on, an abort of its own vectors.
constexpr std::uint32_t dbg_w(unsigned rt, unsigned crm, unsigned opc2) { return mcr(14, 0, rt, 0, crm, opc2); }

TEST(arm_debug_events) {
    constexpr std::uint32_t kLoop = 0x300;
    struct Setup {
        std::uint32_t value = 0, control = 0;   // of the breakpoint or watchpoint
        std::uint32_t context = 0, linked = 0;  // CONTEXTIDR; breakpoint 5, value
        bool on = true;                         // MDBGen
        bool user = false, thumb_code = false;
    };
    // Runs the code at 300 with one of them set, until an abort or for `count` instructions of it.
    const auto run = [&](const Setup& s, bool watch, unsigned step) {
        auto rig = std::make_unique<Rig>();
        rig->load(0, {b(0, 0x100), b(4, 4), b(8, 8), b(0xC, 0x40), b(0x10, 0x80)});
        // Either handler: what the kernel looks at, and then stay.
        rig->load(0x40, {mrc(15, 0, 4, 5, 0, 1), mrc(14, 0, 5, 0, 1, 0), b(0x48, 0x48)});  // IFSR, DBGDSCRint
        rig->load(0x80, {mrc(15, 0, 4, 5, 0, 0), mrc(14, 0, 5, 0, 1, 0), mrc(15, 0, 6, 6, 0, 0),
                         b(0x8C, 0x8C)});  // DFSR, and DFAR
        const auto set = [&](std::uint32_t at, std::uint32_t value, std::uint32_t word) {
            rig->load(at, {movw(0, value & 0xFFFF), movt(0, value >> 16), word});
        };
        set(0x100, s.value, dbg_w(0, 1, watch ? 6 : 4));
        set(0x10C, s.control, dbg_w(0, 1, watch ? 7 : 5));
        set(0x118, s.linked, dbg_w(0, 5, 4));
        set(0x124, s.linked ? 0x0030'01E7u : 0u, dbg_w(0, 5, 5));
        set(0x130, s.context, mcr(15, 0, 0, 13, 0, 1));
        set(0x13C, s.on ? 0x8000u : 0u, dbg_w(0, 2, 2));
        rig->load(0x148,
                  {movw(1, 0x4000), movw(7, kLoop | (s.thumb_code ? 1u : 0u)), s.user ? kCpsUsr : kCpsSvc, bx(7)});
        if (s.thumb_code) {
            rig->load(kLoop, {thumb(0x2201, 0x2202), thumb(0x2203, 0x2204), thumb(0xE7FE, 0xBF00)});  // movs r2, #n
        } else {
            rig->load(kLoop, {mov_imm(2, 1), ldr(3, 1, 8), mov_imm(2, 2), str(2, 1, 8), mov_imm(2, 3), ldrb(3, 1, 0xA),
                              mov_imm(2, 4), b(0x31C, 0x31C)});
        }
        for (unsigned n = 0; n < 60; n += step)
            rig->core.run(step);
        CHECK(!rig->diag.stopped());
        return rig;
    };
    const auto hit = [&](const Rig& rig, bool watch, std::uint32_t at) {
        return rig.core.pc() == (watch ? 0x8Cu : 0x48u) && rig.mode() == kAbt &&
               rig.core.reg(14) == at + (watch ? 8 : 4) && (rig.core.reg(4) & 0x40F) == 2 &&
               (rig.core.reg(5) >> 2 & 0xF) == (watch ? 10u : 1u);
    };
    constexpr std::uint32_t kOn = 1;
    constexpr std::uint32_t kKernel = 2;
    constexpr std::uint32_t kUser = 4;
    constexpr std::uint32_t kWord = 0x1E0;
    for (const unsigned step : {60u, 1u}) {
        auto rig = run({0x308, kOn | kKernel | kUser | kWord}, false, step);
        CHECK(hit(*rig, false, 0x308) && rig->core.reg(2) == 1);  // before the instruction
        CHECK(run({0x308, kOn | kKernel | kUser | kWord, 0, 0, false}, false, step)->core.pc() ==
              0x31C);  // monitor debug is off
        CHECK(run({0x308, kKernel | kUser | kWord}, false, step)->core.pc() == 0x31C);
        CHECK(run({0x308, kOn | kUser | kWord}, false, step)->core.pc() == 0x31C);  // for user mode, in the kernel
        CHECK(hit(*run({0x308, kOn | kUser | kWord, 0, 0, true, true}, false, step), false, 0x308));
        CHECK(run({0x308, kOn | kKernel | kWord, 0, 0, true, true}, false, step)->core.pc() == 0x31C);
        // The half of a word an instruction of Thumb is in.
        rig = run({0x300, kOn | kKernel | 0x180, 0, 0, true, false, true}, false, step);
        CHECK(hit(*rig, false, 0x302) && rig->core.reg(2) == 1);
        // Linked to a breakpoint for a context.
        constexpr std::uint32_t kLinked = 0x0010'0000 | 5 << 16;
        CHECK(hit(*run({0x308, kOn | kKernel | kWord | kLinked, 0x77, 0x77}, false, step), false, 0x308));
        CHECK(run({0x308, kOn | kKernel | kWord | kLinked, 0x78, 0x77}, false, step)->core.pc() == 0x31C);
        // Any instruction but the one there: how a debugger takes one step.
        constexpr std::uint32_t kOthers = 0x0040'0000;
        // The bx at 154 is the first in user mode.
        CHECK(hit(*run({0x154, kOn | kUser | kWord | kOthers, 0, 0, true, true}, false, step), false, 0x300));
        CHECK(hit(*run({0x154, kOn | kUser | kWord | kOthers, 0, 0, true, true, true}, false, step), false, 0x300));
        CHECK(hit(*run({0x150, kOn | kUser | kWord | kOthers, 0, 0, true, true}, false, step), false, 0x154));
        CHECK(hit(*run({0x154, kOn | kUser | 0x180 | kOthers, 0, 0, true, true}, false, step), false,
                  0x154));  // the other half of the word
        CHECK(run({0x154, kOn | kUser | kWord | kOthers}, false, step)->core.pc() == 0x31C);

        constexpr std::uint32_t kLoads = 8;
        constexpr std::uint32_t kStores = 16;
        rig = run({0x4008, kOn | kKernel | kLoads | kStores | kWord}, true, step);
        CHECK(hit(*rig, true, 0x304) && rig->core.reg(6) == 0x4008 && rig->core.reg(2) == 1 &&
              !(rig->core.reg(4) & 0x800));
        CHECK(rig->core.sysreg(14, 0, 0, 6, 0, true) == 0x304 + 8);
        rig = run({0x4008, kOn | kKernel | kStores | kWord}, true, step);
        CHECK(hit(*rig, true, 0x30C) && rig->core.reg(2) == 2 && rig->mem32(0x4008) == 0 &&
              (rig->core.reg(4) & 0x800));                                 // nothing stored
        rig = run({0x4008, kOn | kKernel | kLoads | 4 << 5}, true, step);  // one byte of the word
        CHECK(hit(*rig, true, 0x304));
        CHECK(run({0x4004, kOn | kKernel | kLoads | kStores | kWord}, true, step)->core.pc() == 0x31C);
        CHECK(run({0x4008, kOn | kUser | kLoads | kStores | kWord}, true, step)->core.pc() == 0x31C);
        CHECK(hit(*run({0x4008, kOn | kUser | kLoads | kWord, 0, 0, true, true}, true, step), true, 0x304));
        CHECK(run({0x4008, kOn | kKernel | kLoads | kWord, 0, 0, false}, true, step)->core.pc() == 0x31C);
    }
    // Taken away again, it does nothing.
    Rig rig;
    rig.load(0, {b(0, 0x100), b(4, 4), b(8, 8), b(0xC, 0xC)});
    rig.load(0x100, {movw(0, 0x8000), dbg_w(0, 2, 2), movw(0, 0x120), dbg_w(0, 1, 4), movw(1, 0x1E7), dbg_w(1, 1, 5),
                     mov_imm(1, 0), dbg_w(1, 1, 5), b(0x120, 0x120)});
    rig.core.run(20);
    CHECK(rig.core.pc() == 0x120 && !rig.diag.stopped());
}

// Two cores that share what is translated. Each has its registers, its world, its breakpoints and its
// lines; the code is one thing, and what one of them invalidates is gone for both.
TEST(arm_shared_code) {
    Rig rig;
    ArmCore other(1, rig.bus, rig.diag, &rig.core);
    CHECK(throws<std::logic_error>(
        [&] { other.map_ram(0, rig.ram->bytes().data(), kRamSize / 2); }));  // not what the first has
    other.map_ram(0, rig.ram->bytes().data(), kRamSize);
    CHECK((rig.core.sysreg(15, 0, 0, 0, 5, true) & 3) == 0 && (other.sysreg(15, 0, 0, 0, 5, true) & 3) == 1);  // MPIDR

    // The same code with other registers, turn by turn.
    rig.load(0x100, {add_imm(0, 0, 1), str(0, 1, 0), b(0x108, 0x100)});
    rig.core.set_reg(1, 0x4000);
    other.set_reg(1, 0x4004);
    other.set_reg(0, 100);
    rig.core.set_reg(15, 0x100);
    other.set_reg(15, 0x100);
    for (int n = 0; n < 5; n++) {
        CHECK(rig.core.run(3).cycles == 3);
        CHECK(other.run(6).cycles == 6);
    }
    CHECK(rig.mem32(0x4000) == 5 && rig.mem32(0x4004) == 110 && rig.core.instructions() == 15 &&
          other.instructions() == 30);
    CHECK(throws<std::logic_error>([&] { ArmCore late(2, rig.bus, rig.diag, &rig.core); }));  // one of them has run

    // What the first invalidates, the second does not run any more, though nobody tells it.
    rig.load(0x100, {add_imm(0, 0, 2)});
    rig.load(0x200, {kIcialluis, b(0x204, 0x204)});
    rig.core.set_reg(15, 0x200);
    CHECK(rig.core.run(1).cycles == 1);
    CHECK(other.run(3).cycles == 3 && other.reg(0) == 112);

    // A device asks about the other one in the middle of a run, and the run goes on with its own.
    rig.load(0x300, {str(2, 3, 0x10), add_imm(2, 2, 1), b(0x308, 0x308)});
    rig.core.set_reg(2, 7);
    rig.core.set_reg(3, kDevice);
    rig.core.set_reg(15, 0x300);
    std::uint32_t seen = 0;
    rig.dev->on_write = [&] {
        seen = other.reg(0);
        other.set_irq(0, true);
    };
    CHECK(rig.core.run(4).cycles == 4 && seen == 112 && rig.core.reg(2) == 8 && rig.core.pc() == 0x308);
    CHECK((rig.core.cpsr() & 0x80) && rig.dev->calls.back().value == 7);
    rig.dev->on_write = nullptr;

    // The line is the second one's alone.
    rig.load(0x18, {b(0x18, 0x18)});
    rig.load(0x400, {kCpsieI, add_imm(4, 4, 1), b(0x408, 0x404)});
    rig.core.set_reg(15, 0x400);
    other.set_reg(15, 0x400);
    CHECK(rig.core.run(5).cycles == 5 && rig.core.reg(4) == 2 && rig.mode() == kSvcMode);
    CHECK(other.run(5).cycles == 5 && other.reg(4) == 0 && (other.cpsr() & kModeMask) == kIrq && other.pc() == 0x18);
    other.set_irq(0, false);

    // A cold reset of one leaves the other as it is, and what is translated.
    const std::uint32_t kept = rig.core.reg(4);
    other.reset();
    CHECK(other.pc() == 0 && other.reg(0) == 0 && (other.cpsr() & 0xDF) == (0xC0 | kSvcMode) && other.secure());
    CHECK(rig.core.reg(4) == kept && !(rig.core.cpsr() & 0x80));
    other.set_reg(1, 0x4008);
    other.set_reg(15, 0x100);
    CHECK(other.run(2).cycles == 2 && rig.mem32(0x4008) == 2);
    CHECK((other.sysreg(15, 0, 0, 0, 5, true) & 3) == 1);
}

// A core that starts has nothing translated: what another has kept from before the memory was changed is
// not what it runs, whether it is its first start or the one after a reset.
TEST(arm_shared_cold_start) {
    Rig rig;
    ArmCore other(1, rig.bus, rig.diag, &rig.core);
    other.map_ram(0, rig.ram->bytes().data(), kRamSize);
    rig.load(0x100, {mov_imm(0, 1), b(0x104, 0x100)});
    rig.core.set_reg(15, 0x100);
    rig.core.run(4);
    std::uint8_t* const code = rig.ram->bytes().data() + 0x100;  // a device's write, which no core sees
    code[0] = 2;
    other.set_reg(15, 0x100);
    other.run(4);
    CHECK(rig.core.reg(0) == 1 && other.reg(0) == 2);
    other.reset();
    code[0] = 3;
    other.set_reg(15, 0x100);
    other.run(4);
    CHECK(other.reg(0) == 3);
    CHECK(!rig.diag.stopped());
}

// More code than there is room for: all of it is dropped, and the cores go on as if nothing had been.
TEST(arm_code_memory_is_full) {
    Rig rig;
    ArmCore first(0, rig.bus, rig.diag, nullptr, 8u << 20);
    ArmCore second(1, rig.bus, rig.diag, &first);
    for (ArmCore* core : {&first, &second})
        core->map_ram(0, rig.ram->bytes().data(), kRamSize);
    // Branches to the next word, each a block of its own; at the end one is counted and all begins again.
    constexpr std::uint32_t kFrom = 0x100;
    constexpr std::uint32_t kWords = (kRamSize - kFrom) / 4;
    const auto word = [&](std::uint32_t n) { return rig.ram->bytes().data() + kFrom + 4 * n; };
    const auto put = [&](std::uint32_t n, std::uint32_t value) { std::memcpy(word(n), &value, 4); };
    put(0, add_imm(0, 0, 1));
    put(1, kIciallu);
    put(kWords - 1, b(kRamSize - 4, kFrom));
    for (ArmCore* core : {&first, &second})
        core->set_reg(15, kFrom);
    constexpr std::uint32_t kPasses = 12;
    for (std::uint32_t pass = 0; pass < kPasses; pass++) {
        for (std::uint32_t n = 2; n < kWords - 1; n++) {
            put(n, b(4 * n, 4 * n + 4) ^
                       (pass % 2 ? 0xE0000000u ^ 0xD0000000u : 0));  // always, or if less or equal: to the same place
        }
        // Turns of odd lengths, so that the room ends in the middle of one
        std::uint32_t left[2] = {kWords, kWords};
        while (left[0] || left[1]) {
            for (unsigned c = 0; c < 2; c++) {
                const std::uint32_t turn = std::min(left[c], 997u);
                CHECK((c ? second : first).run(turn).cycles == turn);
                left[c] -= turn;
            }
        }
        CHECK(first.pc() == kFrom && second.pc() == kFrom && first.reg(0) == pass + 1 && second.reg(0) == pass + 1);
    }
    CHECK(!rig.diag.stopped() && first.instructions() == std::uint64_t{kPasses} * kWords);
}

// A breakpoint of one core stops that core and no other, in code that both had run before it was set.
TEST(arm_shared_breakpoint) {
    Rig rig;
    ArmCore other(1, rig.bus, rig.diag, &rig.core);
    other.map_ram(0, rig.ram->bytes().data(), kRamSize);
    rig.load(0, {b(0, 0x100), b(4, 4), b(8, 8), b(0xC, 0xC)});
    rig.load(0x300, {add_imm(2, 2, 1), add_imm(3, 3, 1), b(0x308, 0x300)});
    rig.load(0x100, {movw(0, 0x8000), dbg_w(0, 2, 2), movw(0, 0x304), dbg_w(0, 1, 4), movw(1, 0x1E7), dbg_w(1, 1, 5),
                     b(0x118, 0x300)});
    for (ArmCore* core : {&rig.core, &other}) {
        core->set_reg(15, 0x300);
        core->run(6);
        CHECK(core->reg(2) == 2 && core->reg(3) == 2);
    }
    // The other one is the first to run it again, so it is what translates it.
    rig.core.set_reg(15, 0x100);
    rig.core.run(6);
    other.run(6);
    CHECK(other.pc() == 0x300 && (other.cpsr() & kModeMask) == kSvcMode && other.reg(2) == 4 && other.reg(3) == 4);
    rig.core.run(14);
    CHECK(rig.core.pc() == 0xC && rig.mode() == kAbt && rig.core.reg(2) == 3 && rig.core.reg(3) == 2);
    other.run(6);
    CHECK(other.pc() == 0x300 && other.reg(2) == 6 && other.reg(3) == 6);
    // And after a reset of the first, neither.
    rig.core.reset();
    rig.core.set_reg(15, 0x300);
    rig.core.run(6);
    CHECK(rig.core.pc() == 0x300 && rig.core.reg(3) == 2 && !rig.diag.stopped());
}

// What of debug and of the preload engine is not there stops the run.
TEST(arm_debug_refusals) {
    struct Case {
        const char* what;
        std::uint32_t value, word;
    };
    const Case cases[] = {
        {"write of p14, 0, c0, c5, 5", 0x0020'01E7, dbg_w(0, 5, 5)},  // a breakpoint for a context by itself
        {"write of p14, 0, c0, c7, 0", 1, dbg_w(0, 7, 0)},            // vector catch
        {"write of p14, 0, c0, c5, 0", 1, dbg_w(0, 5, 0)},            // a word for a debugger
    };
    for (const Case& c : cases) {
        Rig rig;
        rig.load(0, {b(0, 0x100), b(4, 4)});
        rig.load(0x100, {movw(0, c.value & 0xFFFF), movt(0, c.value >> 16), c.word, mov_imm(9, 9), b(0x110, 0x110)});
        const RunResult r = rig.core.run(20);
        if (r.reason != StopReason::Fault || rig.diag.report().kind != "unmodelled system register" ||
            !rig.said(c.what) || rig.core.pc() != 0x108 || rig.diag.report().pc != 0x108 || rig.core.reg(9) != 0)
            throw TestFailure(std::string("no stop for ") + c.what + ": " + rig.diag.report().detail);
    }
    Rig rig;  // and zero, which the kernel writes to vector catch, does not
    rig.load(0, {b(0, 0x100), b(4, 4)});
    rig.load(0x100, {mov_imm(0, 0), dbg_w(0, 7, 0), b(0x108, 0x108)});
    rig.core.run(20);
    CHECK(rig.core.pc() == 0x108 && !rig.diag.stopped());
}

// A guest with no usable handler cannot hang the host or bring it down.
TEST(arm_exception_storm_ends) {
    {
        // The undefined-instruction vector holds an undefined instruction.
        Rig rig;
        rig.load(0, {
                        kUdf,  // 00: udf
                        kUdf,  // 04: udf   (and its own vector)
                    });
        rig.core.on_trace = nullptr;  // not a hundred thousand lines
        RunResult r = rig.core.run(100000);
        CHECK(r.cycles == 100000 && r.reason == StopReason::Budget && !rig.diag.stopped());
        CHECK(rig.core.pc() == 4 && rig.mode() == kUnd && rig.core.instructions() == 100000);
        r = rig.core.run(7);
        CHECK(r.cycles == 7 && r.reason == StopReason::Budget && rig.core.pc() == 4);
    }
    {
        // Memory that is all zero runs (zero is andeq r0, r0, r0) until it ends: then
        // the fetch stops the run. It is not an abort for the guest.
        Rig rig;
        const RunResult r = rig.core.run(100000);
        CHECK(r.cycles == kRamSize / 4 && r.reason == StopReason::Fault);
        CHECK(rig.diag.report().kind == "bus fault" && rig.diag.report().pc == kRamSize && rig.said("fetch"));
        CHECK(rig.trace.empty());
    }
    {
        // The vectors are where nothing is mapped.
        Rig rig;
        rig.load(0, {
                        movw(0, 0x0000),          // 00: movw r0, #0
                        movt(0, 0x4000),          // 04: movt r0, #0x4000
                        mcr(15, 0, 0, 12, 0, 0),  // 08: mcr p15, 0, r0, c12, c0, 0  (VBAR = 0x40000000)
                        kUdf,                     // 0C: udf
                        b(0x10, 0x10),            // 10: b .
                    });
        RunResult r = rig.core.run(100000);
        CHECK(r.cycles == 4 && r.reason == StopReason::Fault && rig.diag.stopped());
        CHECK(rig.diag.report().kind == "bus fault" && rig.diag.report().pc == 0x40000004);
        CHECK(rig.said("40000004") && rig.said("fetch") && rig.said("core 0"));
        CHECK(rig.core.pc() == 0x40000004 && rig.mode() == kUnd);
        r = rig.core.run(100);
        CHECK(r.cycles == 0 && r.reason == StopReason::Fault);
    }
    {
        // The MMU is turned on with nothing mapped: the first fetch after what the core has
        // already (arm_mmu_on_unmapped) aborts, and so does the fetch of the abort vector, for
        // ever, with no instruction run in between.
        // That is a stop naming the exception, not a run that never returns.
        Rig rig;
        rig.load(0, {
                        movw(0, 0x4000),         // 00: movw r0, #0x4000
                        mcr(15, 0, 0, 2, 0, 0),  // 04: mcr p15, 0, r0, c2, c0, 0   (TTBR0: a table of zeroes)
                        mov_imm(0, 1),           // 08: mov r0, #1
                        mcr(15, 0, 0, 3, 0, 0),  // 0C: mcr p15, 0, r0, c3, c0, 0   (DACR)
                        mrc(15, 0, 0, 1, 0, 0),  // 10: mrc p15, 0, r0, c1, c0, 0
                        orr_imm(0, 0, 1),        // 14: orr r0, r0, #1
                        mcr(15, 0, 0, 1, 0, 0),  // 18: mcr p15, 0, r0, c1, c0, 0   (SCTLR.M)
                        b(0x1C, 0x10),           // 1C: b 0x10
                    });
        RunResult r = rig.core.run(100000);
        CHECK(r.cycles == 8 && r.reason == StopReason::Fault && rig.diag.stopped());
        CHECK(rig.diag.report().kind == "exception loop" && rig.diag.report().pc == 0xC);
        CHECK(rig.said("core 0") && rig.said("prefetch abort") && rig.said("0000000c"));
        CHECK(rig.mode() == kAbt && rig.core.instructions() == 8);
        r = rig.core.run(100);
        CHECK(r.cycles == 0 && r.reason == StopReason::Fault);
    }
    {
        // One prefetch abort with a handler that can be fetched is the guest's business.
        Rig rig;
        rig.load(0x4000, {0x00000402});  // 0x000xxxxx -> 0x000xxxxx: section; nothing else is mapped
        rig.load(0, {
                        b(0, 0x100),    // 000: b 0x100
                        b(4, 4),        // 004: b .
                        b(8, 8),        // 008: b .
                        b(0xC, 0x300),  // 00C: b 0x300   (prefetch abort)
                    });
        rig.load(0x100, {
                            movw(0, 0x4000),         // 100: movw r0, #0x4000
                            mcr(15, 0, 0, 2, 0, 0),  // 104: mcr p15, 0, r0, c2, c0, 0   (TTBR0)
                            mov_imm(0, 1),           // 108: mov r0, #1
                            mcr(15, 0, 0, 3, 0, 0),  // 10C: mcr p15, 0, r0, c3, c0, 0   (DACR)
                            mrc(15, 0, 0, 1, 0, 0),  // 110: mrc p15, 0, r0, c1, c0, 0
                            orr_imm(0, 0, 1),        // 114: orr r0, r0, #1
                            mcr(15, 0, 0, 1, 0, 0),  // 118: mcr p15, 0, r0, c1, c0, 0   (SCTLR.M)
                            movw(1, 0x0000),         // 11C: movw r1, #0
                            movt(1, 0x0020),         // 120: movt r1, #0x0020
                            bx(1),                   // 124: bx r1   (0x00200000 is not mapped)
                        });
        rig.load(0x300, {
                            mrc(15, 0, 5, 5, 0, 1),  // 300: mrc p15, 0, r5, c5, c0, 1   (IFSR)
                            mrc(15, 0, 6, 6, 0, 2),  // 304: mrc p15, 0, r6, c6, c0, 2   (IFAR)
                            b(0x308, 0x308),         // 308: b .
                        });
        const RunResult r = rig.core.run(15);
        CHECK(r.cycles == 15 && r.reason == StopReason::Budget && !rig.diag.stopped());
        CHECK(rig.core.pc() == 0x308 && rig.mode() == kAbt && rig.core.reg(14) == 0x00200004);
        CHECK((rig.core.reg(5) & 0x40F) == 0x005 && rig.core.reg(6) == 0x00200000);
        CHECK(rig.traced("prefetch abort at 00200000, address 00200000"));
    }
    {
        // A trace receiver that throws: the exception comes out of run(), and the
        // core is left where it was told about.
        Rig rig;
        rig.load(0, {
                        kUdf,     // 00: udf
                        b(4, 4),  // 04: b .
                    });
        rig.core.on_trace = [](const std::string&) { throw std::runtime_error("trace receiver bug"); };
        CHECK(throws<std::runtime_error>([&] { rig.core.run(100); }));
        CHECK(rig.core.instructions() <= 2);
    }
}

}  // namespace

}  // namespace vitaemu
