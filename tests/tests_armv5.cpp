// The radio chip's processor: single instructions and small programs of ours, as words with what they say beside them.
// Expected values are from the ARM Architecture Reference Manual.
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

#include "cpu/armv5/arm_v5.h"
#include "test_util.h"

namespace vitaemu {

namespace {

constexpr std::uint32_t kCode = 0x1000, kThere = 0x2000, kThumb = 1;
constexpr std::uint32_t kN = 1u << 31, kZ = 1u << 30, kC = 1u << 29, kV = 1u << 28, kQ = 1u << 27;
constexpr std::uint32_t kIrqOff = 0x80, kFiqOff = 0x40, kThumbState = 0x20;

using Registers = std::initializer_list<std::pair<unsigned, std::uint32_t>>;

struct Rig {
    Diagnostics diag;
    Bus bus;
    Bytes ram = Bytes(0x4000);
    ArmV5 cpu{{{0, ram}}, bus, diag};

    void put(std::uint32_t at, std::uint32_t word) { wr32(ram, at, word); }
    std::uint32_t word(std::uint32_t at) const { return rd32(ram, at); }
    void arm(std::uint32_t at, std::initializer_list<std::uint32_t> code) {
        for (const std::uint32_t i : code) {
            put(at, i);
            at += 4;
        }
    }
    void thumb(std::uint32_t at, std::initializer_list<std::uint16_t> code) {
        for (const std::uint16_t i : code) {
            wr16(ram, at, i);
            at += 2;
        }
    }
    void step(unsigned count = 1) {
        while (count--)
            cpu.run(1);
        CHECK(!diag.stopped());
    }
    std::uint32_t r(unsigned n) const { return cpu.reg(n); }
};

// What one ARM instruction makes of these registers, and of these flags.
struct One : Rig {
    One(std::uint32_t instruction, Registers registers, std::uint32_t flags = 0) {
        put(kCode, instruction);
        cpu.set_cpsr(ArmV5::kSystem | flags);
        for (const auto& [n, value] : registers)
            cpu.set_reg(n, value);
        cpu.set_reg(15, kCode);
        step();
    }
};

std::uint32_t flags(const Rig& rig) { return rig.cpu.cpsr() & (kN | kZ | kC | kV | kQ); }

struct Case {
    const char* text;
    std::uint32_t instruction, r1, r2, before, r0, flags;
};

void all(std::initializer_list<Case> cases) {
    for (const Case& c : cases) {
        const One rig(c.instruction, {{0, 0x77}, {1, c.r1}, {2, c.r2}, {3, 4}}, c.before);
        if (rig.r(0) != c.r0 || flags(rig) != c.flags) {
            throw TestFailure(std::string(c.text) + ": r0 " + std::to_string(rig.r(0)) + ", flags " +
                              std::to_string(flags(rig) >> 27));
        }
    }
}

TEST(armv5_arithmetic_and_flags) {
    all({
        {"adds r0, r1, r2", 0xE0910002, 0x7FFFFFFF, 1, 0, 0x80000000, kN | kV},
        {"adds r0, r1, r2, carry", 0xE0910002, 0xFFFFFFFF, 1, 0, 0, kZ | kC},
        {"adcs r0, r1, r2", 0xE0B10002, 0xFFFFFFFF, 0, kC, 0, kZ | kC},
        {"subs r0, r1, r2", 0xE0510002, 5, 5, 0, 0, kZ | kC},
        {"subs r0, r1, r2, borrow", 0xE0510002, 0, 1, 0, 0xFFFFFFFF, kN},
        {"subs r0, r1, r2, overflow", 0xE0510002, 0x80000000, 1, 0, 0x7FFFFFFF, kC | kV},
        {"sbcs r0, r1, r2", 0xE0D10002, 5, 3, 0, 1, kC},
        {"rsbs r0, r1, r2", 0xE0710002, 3, 5, 0, 2, kC},
        {"rscs r0, r1, r2", 0xE0F10002, 3, 5, 0, 1, kC},
        {"cmp r1, r2", 0xE1510002, 1, 2, 0, 0x77, kN},
        {"cmn r1, r2", 0xE1710002, 0xFFFFFFFF, 1, 0, 0x77, kZ | kC},
        {"add r0, r1, r2", 0xE0810002, 0xFFFFFFFF, 1, kN, 0, kN},
    });
}

TEST(armv5_logic_and_shifts) {
    all({
        {"ands r0, r1, r2", 0xE0110002, 0xF0F0, 0xFF00, kC | kV, 0xF000, kC | kV},
        {"eors r0, r1, r2", 0xE0310002, 0xFF, 0xFF, 0, 0, kZ},
        {"orrs r0, r1, r2", 0xE1910002, 0x80000000, 1, 0, 0x80000001, kN},
        {"bics r0, r1, r2", 0xE1D10002, 0xFF, 0x0F, 0, 0xF0, 0},
        {"mvns r0, r2", 0xE1F00002, 0, 0xFFFFFFFF, 0, 0, kZ},
        {"tst r1, r2", 0xE1110002, 1, 2, 0, 0x77, kZ},
        {"teq r1, r2", 0xE1310002, 1, 0x80000000, 0, 0x77, kN},
        {"movs r0, r2, lsl #1", 0xE1B00082, 0, 0x80000001, 0, 2, kC},
        {"movs r0, r2, lsr #32", 0xE1B00022, 0, 0x80000000, 0, 0, kZ | kC},
        {"movs r0, r2, asr #32", 0xE1B00042, 0, 0x80000000, 0, 0xFFFFFFFF, kN | kC},
        {"movs r0, r2, ror #4", 0xE1B00262, 0, 0x1F, 0, 0xF0000001, kN | kC},
        {"movs r0, r2, rrx", 0xE1B00062, 0, 1, kC, 0x80000000, kN | kC},
        {"movs r0, r2, lsl r3", 0xE1B00312, 0, 0x18000000, 0, 0x80000000, kN | kC},
        {"movs r0, #0xF0000000", 0xE3B0020F, 0, 0, 0, 0xF0000000, kN | kC},
        {"movs r0, #1", 0xE3B00001, 0, 0, kC, 1, kC},
    });
    // By a register that says 32 or more: only its lowest byte counts
    const One by32(0xE1B00312, {{2, 1}, {3, 0x120}});  // movs r0, r2, lsl r3
    CHECK(by32.r(0) == 0 && flags(by32) == (kZ | kC));
    const One by33(0xE1B00312, {{2, 1}, {3, 33}}, kC);
    CHECK(by33.r(0) == 0 && flags(by33) == kZ);
    const One by0(0xE1B00332, {{2, 1}, {3, 0x100}}, kC);  // movs r0, r2, lsr r3
    CHECK(by0.r(0) == 1 && flags(by0) == kC);
}

TEST(armv5_multiplies) {
    CHECK(One(0xE0000291, {{1, 7}, {2, 0xFFFFFFFF}}).r(0) == 0xFFFFFFF9);     // mul r0, r1, r2
    CHECK(One(0xE0203291, {{1, 7}, {2, 6}, {3, 100}}).r(0) == 142);           // mla r0, r1, r2, r3
    const One unsigned_long(0xE0843291, {{1, 0xFFFFFFFF}, {2, 0xFFFFFFFF}});  // umull r3, r4, r1, r2
    CHECK(unsigned_long.r(3) == 1 && unsigned_long.r(4) == 0xFFFFFFFE);
    const One signed_long(0xE0C43291, {{1, 0xFFFFFFFF}, {2, 5}});  // smull r3, r4, r1, r2
    CHECK(signed_long.r(3) == 0xFFFFFFFB && signed_long.r(4) == 0xFFFFFFFF);
    const One added(0xE0A43291, {{1, 2}, {2, 3}, {3, 0xFFFFFFFF}, {4, 1}});  // umlal r3, r4, r1, r2
    CHECK(added.r(3) == 5 && added.r(4) == 2);

    CHECK(One(0xE16002A1, {{1, 0xFFFF0003}, {2, 4}}).r(0) == 0xFFFFFFFC);       // smultb r0, r1, r2
    const One halves(0xE1003281, {{1, 0x7FFF}, {2, 0x7FFF}, {3, 0x7FFFFFFF}});  // smlabb r0, r1, r2, r3
    CHECK(halves.r(0) == 0x7FFFFFFF + 0x3FFF0001u && flags(halves) == kQ);
    CHECK(One(0xE12002A1, {{1, 0x10000}, {2, 0x8000}}).r(0) == 0xFFFF8000);  // smulwb r0, r1, r2
    const One into_long(0xE1443281, {{1, 2}, {2, 0xFFFF}, {3, 1}, {4, 0}});  // smlalbb r3, r4, r1, r2
    CHECK(into_long.r(3) == 0xFFFFFFFF && into_long.r(4) == 0xFFFFFFFF);
}

TEST(armv5_saturating_and_leading_zeros) {
    all({
        {"qadd r0, r1, r2", 0xE1020051, 0x7FFFFFFF, 1, 0, 0x7FFFFFFF, kQ},
        {"qsub r0, r1, r2", 0xE1220051, 0x80000000, 1, 0, 0x80000000, kQ},
        {"qdadd r0, r1, r2", 0xE1420051, 1, 0x40000000, 0, 0x7FFFFFFF, kQ},
        {"qdsub r0, r1, r2", 0xE1620051, 10, 3, kQ, 4, kQ},
        {"clz r0, r1", 0xE16F0F11, 0x00010000, 0, 0, 15, 0},
        {"clz r0, r1 of 0", 0xE16F0F11, 0, 0, 0, 32, 0},
    });
}

TEST(armv5_conditions) {
    // For each condition: the flags it holds with, and those it does not
    const std::uint32_t holds[][2] = {{kZ, 0}, {0, kZ},       {kC, 0},  {0, kC},       {kN, 0}, {0, kN}, {kV, 0},
                                      {0, kV}, {kC, kC | kZ}, {kZ, kC}, {kN | kV, kN}, {kN, 0}, {0, kZ}, {kZ, 0}};
    for (std::uint32_t c = 0; c < std::size(holds); c++) {
        const std::uint32_t mov = c << 28 | 0x03A00001;  // mov<c> r0, #1
        CHECK(One(mov, {{0, 0}}, holds[c][0]).r(0) == 1);
        CHECK(One(mov, {{0, 0}}, holds[c][1]).r(0) == 0);
    }
}

TEST(armv5_loads_and_stores) {
    const auto load = [](std::uint32_t instruction, std::uint32_t r1, std::uint32_t r2 = 0) {
        Rig rig;
        rig.put(kCode, instruction);
        rig.put(kThere, 0x80818283);
        rig.put(kThere + 4, 0x04050607);
        rig.cpu.set_reg(1, r1);
        rig.cpu.set_reg(2, r2);
        rig.cpu.set_reg(15, kCode);
        rig.step();
        return std::pair(rig.r(0), rig.r(1));
    };
    CHECK(load(0xE5910004, kThere) == std::pair(0x04050607u, kThere));             // ldr r0, [r1, #4]
    CHECK(load(0xE5B10004, kThere) == std::pair(0x04050607u, kThere + 4));         // ldr r0, [r1, #4]!
    CHECK(load(0xE4910004, kThere) == std::pair(0x80818283u, kThere + 4));         // ldr r0, [r1], #4
    CHECK(load(0xE7110102, kThere + 8, 1) == std::pair(0x04050607u, kThere + 8));  // ldr r0, [r1, -r2, lsl #2]
    CHECK(load(0xE5910000, kThere + 1).first == 0x83808182);                       // ldr r0, [r1]: turned
    CHECK(load(0xE5D10003, kThere).first == 0x80);                                 // ldrb r0, [r1, #3]
    CHECK(load(0xE1D100B2, kThere).first == 0x8081);                               // ldrh r0, [r1, #2]
    CHECK(load(0xE1D100D1, kThere).first == 0xFFFFFF82);                           // ldrsb r0, [r1, #1]
    CHECK(load(0xE1D100F2, kThere).first == 0xFFFF8081);                           // ldrsh r0, [r1, #2]
    CHECK(load(0xE1C100D0, kThere) == std::pair(0x80818283u, 0x04050607u));        // ldrd r0, r1, [r1]

    Rig rig;
    rig.arm(kCode, {
                       0xE5810000,  // str r0, [r1]
                       0xE5C12005,  // strb r2, [r1, #5]
                       0xE1C120B6,  // strh r2, [r1, #6]
                       0xE1C120F8,  // strd r2, r3, [r1, #8]
                       0xE1014092,  // swp r4, r2, [r1]
                       0xE1415092,  // swpb r5, r2, [r1]
                   });
    for (const auto& [n, value] : {std::pair(0u, 0x11223344u), {1, kThere}, {2, 0xAABBCCDD}, {3, 0x55667788}})
        rig.cpu.set_reg(n, value);
    rig.cpu.set_reg(15, kCode);
    rig.step(4);
    CHECK(rig.word(kThere) == 0x11223344 && rig.word(kThere + 4) == 0xCCDDDD00);
    CHECK(rig.word(kThere + 8) == 0xAABBCCDD && rig.word(kThere + 12) == 0x55667788);
    rig.step(2);
    CHECK(rig.r(4) == 0x11223344 && rig.r(5) == 0xDD && rig.word(kThere) == 0xAABBCCDD);
}

TEST(armv5_loads_and_stores_of_many) {
    struct Way {
        std::uint32_t store;  // of r0 and r1 with r2
        std::uint32_t lowest, r2;
    };
    for (const Way& way : {Way{0xE8A20003, kThere, kThere + 8},         // stmia r2!, {r0, r1}
                           Way{0xE9A20003, kThere + 4, kThere + 8},     // stmib r2!, {r0, r1}
                           Way{0xE8220003, kThere - 4, kThere - 8},     // stmda r2!, {r0, r1}
                           Way{0xE9220003, kThere - 8, kThere - 8}}) {  // stmdb r2!, {r0, r1}
        Rig rig;
        rig.put(kCode, way.store);
        for (const auto& [n, value] : {std::pair(0u, 10u), {1, 11}, {2, kThere}})
            rig.cpu.set_reg(n, value);
        rig.cpu.set_reg(15, kCode);
        rig.step();
        CHECK(rig.word(way.lowest) == 10 && rig.word(way.lowest + 4) == 11 && rig.r(2) == way.r2);
        rig.put(kCode + 4, (way.store ^ 0x01800000) | 1u << 20);  // and back: the load goes the other way
        rig.cpu.set_reg(0, 0);
        rig.cpu.set_reg(1, 0);
        rig.step();
        CHECK(rig.r(0) == 10 && rig.r(1) == 11 && rig.r(2) == kThere);
    }
    // ldmia r2, {r0, pc}: the lowest bit chooses Thumb code
    Rig rig;
    rig.put(kCode, 0xE8928001);
    rig.put(kThere, 5);
    rig.put(kThere + 4, 0x3000 | kThumb);
    rig.cpu.set_reg(2, kThere);
    rig.cpu.set_reg(15, kCode);
    rig.step();
    CHECK(rig.r(0) == 5 && rig.cpu.pc() == 0x3000 && (rig.cpu.cpsr() & kThumbState));
}

TEST(armv5_branches) {
    CHECK(One(0xEA000002, {}).cpu.pc() == kCode + 16);  // b .+16
    const One link(0xEBFFFFFE, {});                     // bl .
    CHECK(link.cpu.pc() == kCode && link.r(14) == kCode + 4);
    const One exchange(0xE12FFF13, {{3, kThere | kThumb}});  // bx r3
    CHECK(exchange.cpu.pc() == kThere && (exchange.cpu.cpsr() & kThumbState));
    const One both(0xE12FFF33, {{3, kThere}});  // blx r3
    CHECK(both.cpu.pc() == kThere && both.r(14) == kCode + 4 && !(both.cpu.cpsr() & kThumbState));
    const One half(0xFB000000, {});  // blx .+10, which is Thumb code
    CHECK(half.cpu.pc() == kCode + 10 && half.r(14) == kCode + 4 && (half.cpu.cpsr() & kThumbState));
}

TEST(armv5_thumb_program) {
    // The sum of four words, by a function with a frame, called from ARM code
    Rig rig;
    rig.arm(kCode, {
                       0xE3A00A02,  // mov r0, #0x2000
                       0xE3A01004,  // mov r1, #4
                       0xE3A0DA03,  // mov sp, #0x3000
                       0xFA00003B,  // blx kCode + 0x100
                       0xEAFFFFFE,  // b .
                   });
    rig.thumb(kCode + 0x100, {
                                 0xB510,          // push {r4, lr}
                                 0x0004,          // movs r4, r0
                                 0x2000,          // movs r0, #0
                                 0xCC04,          // loop: ldmia r4!, {r2}
                                 0xF000, 0xF803,  // bl add
                                 0x3901,          // subs r1, #1
                                 0xD1FA,          // bne loop
                                 0xBD10,          // pop {r4, pc}
                                 0x1880,          // add: adds r0, r0, r2
                                 0x4770,          // bx lr
                             });
    rig.arm(kThere, {1, 20, 300, 4000});
    rig.cpu.set_reg(4, 99);
    rig.cpu.set_reg(15, kCode);
    rig.step(4 + 3 + 4 * 7 + 1);
    CHECK(rig.cpu.pc() == kCode + 16 && !(rig.cpu.cpsr() & kThumbState));
    CHECK(rig.r(0) == 4321 && rig.r(4) == 99 && rig.r(13) == 0x3000);
}

TEST(armv5_thumb_reads_beside_itself) {
    Rig rig;
    rig.thumb(kCode + 2, {
                             0x4801,  // ldr r0, [pc, #4]
                             0xA101,  // add r1, pc, #4
                             0x4478,  // add r0, pc
                         });
    rig.put(kCode + 8, 0x100);
    rig.cpu.set_reg(15, (kCode + 2) | kThumb);
    rig.step(2);
    CHECK(rig.r(0) == 0x100 && rig.r(1) == kCode + 12);
    rig.step(1);
    CHECK(rig.r(0) == 0x100 + kCode + 10);
}

TEST(armv5_modes_and_status) {
    Rig rig;
    CHECK(rig.cpu.cpsr() == (ArmV5::kSupervisor | kIrqOff | kFiqOff) && rig.cpu.pc() == 0);
    rig.cpu.set_reg(13, 1);
    rig.arm(0, {
                   0xE321F012,  // msr cpsr_c, #0x12: IRQ mode
                   0xE3A0D002,  // mov sp, #2
                   0xE328F20A,  // msr cpsr_f, #0xA0000000
                   0xE10F0000,  // mrs r0, cpsr
                   0xE321F0D1,  // msr cpsr_c, #0xD1: FIQ mode
                   0xE3A08008,  // mov r8, #8
                   0xE169F000,  // msr spsr_fc, r0
                   0xE14F1000,  // mrs r1, spsr
                   0xE321F0D3,  // msr cpsr_c, #0xD3
               });
    rig.cpu.set_reg(8, 88);
    rig.step(9);
    CHECK(rig.r(0) == (kN | kC | ArmV5::kInterrupt) && rig.r(1) == rig.r(0));
    CHECK(rig.r(13) == 1 && rig.r(8) == 88);
}

TEST(armv5_software_interrupt) {
    Rig rig;
    rig.arm(0x08, {0xE1B0F00E});  // movs pc, lr
    rig.thumb(kCode, {0xDF12});   // swi 0x12
    rig.cpu.set_cpsr(ArmV5::kUser | kC);
    rig.cpu.set_reg(15, kCode | kThumb);
    rig.step();
    CHECK(rig.cpu.pc() == 0x08 && rig.r(14) == kCode + 2 && rig.cpu.last_trap() == kCode);
    CHECK(rig.cpu.cpsr() == (ArmV5::kSupervisor | kC | kIrqOff));
    CHECK(rig.cpu.spsr() == (ArmV5::kUser | kC | kThumbState));
    rig.step();
    CHECK(rig.cpu.pc() == kCode + 2 && rig.cpu.cpsr() == (ArmV5::kUser | kC | kThumbState));
}

TEST(armv5_interrupts) {
    Rig rig;
    rig.arm(0x18, {0xE25EF004});                           // subs pc, lr, #4
    rig.arm(0x1C, {0xE25EF004});                           // the same
    rig.arm(kCode, {0xE2800001, 0xE2800001, 0xE2800001});  // add r0, r0, #1
    rig.cpu.set_cpsr(ArmV5::kSystem | kIrqOff);
    rig.cpu.set_reg(15, kCode);
    rig.cpu.set_irq(ArmV5::kIrq, true);
    rig.step();
    CHECK(rig.r(0) == 1);  // held off
    rig.cpu.set_cpsr(ArmV5::kSystem);
    rig.cpu.set_irq(ArmV5::kFiq, true);
    const std::uint32_t at = rig.cpu.pc();
    CHECK(at == kCode + 4);
    rig.step();  // the fast one comes first: it has run its one instruction, which goes back
    CHECK(rig.cpu.pc() == at && rig.r(0) == 1);
    rig.cpu.set_irq(ArmV5::kFiq, false);
    rig.step();
    CHECK(rig.cpu.pc() == at);
    rig.cpu.set_irq(ArmV5::kIrq, false);
    rig.step(2);
    CHECK(rig.r(0) == 3 && rig.cpu.cpsr() == ArmV5::kSystem);
}

TEST(armv5_waits_for_an_interrupt) {
    Rig rig;
    rig.arm(kCode, {0xEE070F90, 0xE3A00001});  // mcr p15, 0, r0, c7, c0, 4; mov r0, #1
    rig.cpu.set_reg(15, kCode);                // interrupts are off: the line wakes it all the same
    const RunResult result = rig.cpu.run(1000);
    CHECK(result.reason == StopReason::Sleep && rig.cpu.sleeping() && rig.r(0) == 0);
    rig.cpu.set_irq(ArmV5::kIrq, true);
    CHECK(!rig.cpu.sleeping());
    rig.step();
    CHECK(rig.r(0) == 1 && rig.cpu.pc() == kCode + 8);
}

TEST(armv5_high_vectors) {
    Diagnostics diag;
    Bus bus;
    Bytes low(0x100);
    Bytes high(0x100);
    wr32(high, 0x00, 0xEF000000);  // swi 0
    wr32(high, 0x08, 0xEE111F10);  // mrc p15, 0, r1, c1, c0, 0
    wr32(high, 0x0C, 0xE3C11A02);  // bic r1, r1, #0x2000
    wr32(high, 0x10, 0xEE011F10);  // mcr p15, 0, r1, c1, c0, 0
    wr32(high, 0x14, 0xEF000000);  // swi 0
    ArmV5 cpu({{0, low}, {0xFFFF0000, high, false}}, bus, diag, ArmV5::Vectors::High);
    CHECK(cpu.pc() == 0xFFFF0000);
    cpu.run(1);
    CHECK(cpu.pc() == 0xFFFF0008);
    for (int n = 0; n < 4; n++)
        cpu.run(1);
    CHECK(cpu.pc() == 0x00000008 && cpu.reg(14) == 0xFFFF0018);  // the program has put them at 0
    cpu.reset();
    CHECK(cpu.pc() == 0xFFFF0000 && !diag.stopped());
}

TEST(armv5_undefined_instructions) {
    Rig rig;
    rig.put(kCode, 0xE7F000F0);  // udf #0
    rig.cpu.set_cpsr(ArmV5::kSystem);
    rig.cpu.set_reg(15, kCode);
    rig.cpu.run(1);
    CHECK(rig.cpu.pc() == 0x04 && rig.r(14) == kCode + 4 && rig.cpu.spsr() == ArmV5::kSystem);
}

TEST(armv5_stops_where_nothing_is) {
    Rig rig;
    rig.put(kCode, 0xE5910000);  // ldr r0, [r1]
    rig.cpu.set_reg(1, 0x8000'0000);
    rig.cpu.set_reg(15, kCode);
    CHECK(rig.cpu.run(10).reason == StopReason::Fault);
    CHECK(rig.diag.stopped() && rig.diag.report().pc == kCode);
    CHECK(rig.diag.report().detail.find("80000000") != std::string::npos);
}

TEST(armv5_fetches_what_is_patched) {
    Diagnostics diag;
    Bus bus;
    Bytes rom(0x100);
    Bytes code(0x100);
    wr32(rom, 0, 0xE5910000);   // ldr r0, [r1]
    wr32(code, 0, 0xE5912000);  // ldr r2, [r1], which is fetched
    ArmV5 cpu({{0, rom, false, code}}, bus, diag);
    cpu.run(1);
    CHECK(cpu.reg(2) == 0xE5910000 && cpu.reg(0) == 0);
    wr32(code, 4, 0xE5810000);  // str r0, [r1]: a ROM does not take it
    cpu.run(1);
    CHECK(diag.stopped() && rd32(rom, 0) == 0xE5910000);
}

}  // namespace
}  // namespace vitaemu
