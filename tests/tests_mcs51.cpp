// The processors in the radio chip's radios: single instructions and small programs of ours, as bytes with what they
// say beside them. Expected values are from Intel's MCS-51 Programmer's Guide and Instruction Set.
#include <algorithm>
#include <initializer_list>
#include <optional>
#include <span>
#include <stdexcept>
#include <vector>

#include "cpu/mcs51/mcs51.h"
#include "cpu/mcs51/mcs51_timers.h"
#include "test_util.h"

namespace vitaemu {

namespace {

constexpr std::uint8_t kCarry = 0x80, kHalf = 0x40, kOverflow = 0x04, kParity = 0x01;

// Special function registers and external memory that only keep what is put there
struct Kept final : Device {
    Bytes bytes = Bytes(Mcs51::kSpecial + 0x100);
    const char* name() const override { return "kept"; }
    std::uint32_t read(Addr offset, unsigned /*size*/) override { return bytes[offset]; }
    void write(Addr offset, unsigned /*size*/, std::uint32_t value) override {
        bytes[offset] = static_cast<std::uint8_t>(value);
    }
};

struct Rig {
    Diagnostics diag;
    Kept around;
    Bytes program = Bytes(Mcs51::kProgramSize);
    Mcs51 cpu{program, around, diag};

    explicit Rig(std::initializer_list<std::uint8_t> code = {}) { put(0, code); }
    void put(std::uint16_t at, std::initializer_list<std::uint8_t> code) {
        std::ranges::copy(code, std::span(program).subspan(at).begin());
    }
    // The cycles that so many instructions took
    std::uint64_t step(unsigned count = 1) {
        std::uint64_t cycles = 0;
        while (count--)
            cycles += cpu.run(1).cycles;
        CHECK(!diag.stopped());
        return cycles;
    }
    std::uint8_t ram(std::uint8_t at) { return cpu.ram()[at]; }
    std::uint8_t special(std::uint8_t at) const { return around.bytes[Mcs51::kSpecial + at]; }
};

// What one instruction makes of the accumulator and the status word
void one(std::initializer_list<std::uint8_t> code, std::uint8_t a, std::uint8_t psw, std::uint8_t gives,
         std::uint8_t with) {
    Rig rig(code);
    rig.cpu.set_a(a);
    rig.cpu.set_psw(psw);
    rig.step();
    CHECK(rig.cpu.a() == gives);
    CHECK(rig.cpu.psw() == with);
}

TEST(mcs51_adds_and_subtracts) {
    one({0x24, 0xAA}, 0xC3, 0, 0x6D, kCarry | kOverflow | kParity);       // ADD A, #AA
    one({0x24, 0x01}, 0x0F, kCarry, 0x10, kHalf | kParity);               // the carry that was there is not added
    one({0x34, 0xAA}, 0xC3, kCarry, 0x6E, kCarry | kOverflow | kParity);  // ADDC
    one({0x34, 0x00}, 0xFF, kCarry, 0x00, kCarry | kHalf);
    one({0x94, 0x54}, 0xC9, kCarry, 0x74, kOverflow);  // SUBB
    one({0x94, 0x01}, 0x00, 0, 0xFF, kCarry | kHalf);
    one({0x94, 0xFF}, 0x7F, 0, 0x80, kCarry | kOverflow | kParity);
}

TEST(mcs51_decimal_digits) {
    one({0xD4}, 0xBE, kCarry, 0x24, kCarry);  // 56 and 67 and 1, added: 124
    one({0xD4}, 0xC9, 0, 0x29, kCarry | kParity);
    one({0xD4}, 0x42, kHalf, 0x48, kHalf);
    one({0xD4}, 0x9A, 0, 0x00, kCarry);
    one({0xC4}, 0xC5, 0, 0x5C, 0);  // SWAP
}

TEST(mcs51_rotates) {
    one({0x03}, 0xC5, 0, 0xE2, 0);
    one({0x23}, 0xC5, 0, 0x8B, 0);
    one({0x13}, 0xC5, 0, 0x62, kCarry | kParity);
    one({0x33}, 0xC5, 0, 0x8A, kCarry | kParity);
    one({0x13}, 0x00, kCarry, 0x80, kParity);
}

TEST(mcs51_multiplies_and_divides) {
    Rig rig({0xA4, 0x84});  // MUL AB; DIV AB
    rig.cpu.set_a(80);
    rig.cpu.set_b(160);
    rig.cpu.set_psw(kCarry);
    CHECK(rig.step() == 4);
    CHECK(rig.cpu.a() == 0x00 && rig.cpu.b() == 0x32 && rig.cpu.psw() == kOverflow);
    rig.cpu.set_a(251);
    rig.cpu.set_b(18);
    CHECK(rig.step() == 4);
    CHECK(rig.cpu.a() == 13 && rig.cpu.b() == 17 && rig.cpu.psw() == kParity);

    Rig by_zero({0x84});
    by_zero.cpu.run(1);
    CHECK(by_zero.diag.stopped());
}

TEST(mcs51_moves) {
    Rig rig({
        0x78, 0x90,        // MOV R0, #90
        0x76, 0x12,        // MOV @R0, #12: the upper half of its memory
        0x75, 0x90, 0x34,  // MOV 90, #34: a special function register
        0x86, 0x91,        // MOV 91, @R0
        0xE5, 0x90,        // MOV A, 90
        0xC6,              // XCH A, @R0
        0xD6,              // XCHD A, @R0
        0x85, 0x91, 0x30,  // MOV 30, 91
        0xAF, 0x30,        // MOV R7, 30
    });
    rig.step(4);
    CHECK(rig.ram(0x90) == 0x12 && rig.special(0x90) == 0x34 && rig.special(0x91) == 0x12);
    rig.step(2);
    CHECK(rig.cpu.a() == 0x12 && rig.ram(0x90) == 0x34);
    rig.step();
    CHECK(rig.cpu.a() == 0x14 && rig.ram(0x90) == 0x32);
    CHECK(rig.step() == 2);
    CHECK(rig.ram(0x30) == 0x12);
    rig.step();
    CHECK(rig.ram(7) == 0x12);
}

TEST(mcs51_register_banks) {
    Rig rig({0x75, 0xD0, 0x18, 0x7B, 0x55, 0x0B, 0xEB});  // MOV PSW, #18; MOV R3, #55; INC R3; MOV A, R3
    rig.step(4);
    CHECK(rig.ram(0x1B) == 0x56 && rig.ram(3) == 0 && rig.cpu.a() == 0x56);
}

TEST(mcs51_memories_outside) {
    Rig rig({
        0x90, 0x12, 0x34,  // MOV DPTR, #1234
        0x74, 0x5A,        // MOV A, #5A
        0xF0,              // MOVX @DPTR, A
        0xA3,              // INC DPTR
        0xE0,              // MOVX A, @DPTR
        0x75, 0xA0, 0x12,  // MOV P2, #12
        0x79, 0x34,        // MOV R1, #34
        0xE3,              // MOVX A, @R1
        0x74, 0x02,        // MOV A, #2
        0x83,              // MOVC A, @A+PC: the second byte after it
    });
    rig.put(0x0013, {0x77});
    rig.step(3);
    CHECK(rig.around.bytes[0x1234] == 0x5A);
    rig.step(2);
    CHECK(rig.cpu.a() == 0 && rig.cpu.dptr() == 0x1235);
    rig.step(3);
    CHECK(rig.cpu.a() == 0x5A);
    rig.step(2);
    CHECK(rig.cpu.a() == 0x77);
}

TEST(mcs51_bits) {
    Rig rig({
        0xD2, 0x0B,        // SETB 0B: bit 3 of the byte 21
        0xA2, 0x0B,        // MOV C, 0B
        0x92, 0xC1,        // MOV C1, C: bit 1 of the register C0
        0xB0, 0x0B,        // ANL C, /0B
        0x72, 0xC1,        // ORL C, C1
        0x10, 0xC1, 0x10,  // JBC C1, over 16 bytes
    });
    rig.step();
    CHECK(rig.ram(0x21) == 0x08);
    rig.step(2);
    CHECK(rig.special(0xC0) == 0x02 && rig.cpu.psw() == kCarry);
    rig.step();
    CHECK(rig.cpu.psw() == 0);
    rig.step();
    CHECK(rig.cpu.psw() == kCarry);
    CHECK(rig.step() == 2);
    CHECK(rig.special(0xC0) == 0 && rig.cpu.pc() == 0x1D);
}

TEST(mcs51_jumps) {
    Rig rig({0xB4, 0x20, 0x04});  // CJNE A, #20, over 4 bytes
    rig.cpu.set_a(0x1F);
    rig.step();
    CHECK(rig.cpu.pc() == 7 && rig.cpu.psw() == (kCarry | kParity));
    rig.put(7, {0xD8, 0xFE});  // DJNZ R0, itself
    rig.cpu.ram()[0] = 3;
    rig.step(2);
    CHECK(rig.cpu.pc() == 7 && rig.ram(0) == 1);
    rig.step();
    CHECK(rig.cpu.pc() == 9 && rig.ram(0) == 0);
    rig.put(9, {0x90, 0x40, 0x00, 0x73});  // MOV DPTR, #4000; JMP @A+DPTR
    rig.step(2);
    CHECK(rig.cpu.pc() == 0x401F);
    rig.put(0x401F, {0xE1, 0x23});  // AJMP 4723
    rig.step();
    CHECK(rig.cpu.pc() == 0x4723);
}

TEST(mcs51_calls) {
    Rig rig({0x12, 0x12, 0x34});                            // LCALL 1234
    rig.put(0x1234, {0xC0, 0x08, 0xD0, 0xF0, 0x31, 0x00});  // PUSH 08; POP B; ACALL 1100
    rig.put(0x1100, {0x22});                                // RET
    CHECK(rig.step() == 2);
    CHECK(rig.cpu.pc() == 0x1234 && rig.cpu.sp() == 9 && rig.ram(8) == 0x03 && rig.ram(9) == 0x00);
    rig.step(2);
    CHECK(rig.cpu.b() == 0x03 && rig.cpu.sp() == 9);
    rig.step();
    CHECK(rig.cpu.pc() == 0x1100 && rig.ram(10) == 0x3A && rig.ram(11) == 0x12);
    rig.step();
    CHECK(rig.cpu.pc() == 0x123A);
}

// Requests in the order of their urgency, until they are accepted
struct Requests final : Mcs51InterruptController {
    std::vector<Mcs51Interrupt> waiting;
    std::optional<Mcs51Interrupt> highest() override {
        return waiting.empty() ? std::nullopt : std::optional(waiting.front());
    }
    void accept(std::uint16_t /*vector*/) override { waiting.erase(waiting.begin()); }
};

TEST(mcs51_interrupts) {
    Rig rig;  // NOPs
    Requests requests;
    rig.cpu.set_interrupts(&requests);
    rig.put(0x0B, {0x00, 0x32});  // NOP; RETI
    rig.put(0x1B, {0x32});

    requests.waiting = {{0x0B, 0}};
    CHECK(rig.step() == 2);
    CHECK(rig.cpu.pc() == 0x0B && requests.waiting.empty());
    requests.waiting = {{0x1B, 0}};  // no more urgent than the one that runs
    rig.step();
    CHECK(rig.cpu.pc() == 0x0C);
    requests.waiting = {{0x1B, 1}};
    rig.step();
    CHECK(rig.cpu.pc() == 0x1B);
    rig.step(2);  // both RETI: after the first, one more instruction goes before any interrupt
    CHECK(rig.cpu.pc() == 0);
    requests.waiting = {{0x0B, 0}};
    rig.step();
    CHECK(rig.cpu.pc() == 1);
    rig.step();
    CHECK(rig.cpu.pc() == 0x0B);

    rig.cpu.reset();
    rig.cpu.hold_interrupts();
    requests.waiting = {{0x0B, 0}};
    rig.step();
    CHECK(rig.cpu.pc() == 1);
}

TEST(mcs51_sleeps_until_an_interrupt) {
    Rig rig({0x75, 0x87, 0x01, 0x04});  // MOV PCON, #1; INC A
    Requests requests;
    rig.cpu.set_interrupts(&requests);
    rig.step();
    CHECK(rig.cpu.sleeping());
    const RunResult result = rig.cpu.run(100);
    CHECK(result.reason == StopReason::Sleep && result.cycles == 0 && rig.cpu.now() == 2);
    rig.cpu.pass(100);
    CHECK(rig.cpu.now() == 102);
    requests.waiting = {{0x0B, 0}};
    rig.put(0x0B, {0x32});  // RETI
    rig.step(3);
    CHECK(!rig.cpu.sleeping() && rig.cpu.a() == 1);
}

// The processor with its timers, which count its machine cycles
struct Timed {
    Diagnostics diag;
    Kept others;  // what is not the timers'
    Bytes program = Bytes(Mcs51::kProgramSize);
    Mcs51Timers timers{[this] { return cpu.now(); }, others};
    Mcs51 cpu{program, timers, diag};

    Timed() { cpu.set_interrupts(&timers); }
    void put(std::uint16_t at, std::initializer_list<std::uint8_t> code) {
        std::ranges::copy(code, std::span(program).subspan(at).begin());
    }
    void run(std::uint64_t cycles) {
        cpu.run(cycles);
        CHECK(!diag.stopped());
    }
    std::uint8_t special(Addr at) { return static_cast<std::uint8_t>(timers.read(Mcs51::kSpecial + at, 1)); }
    void set(Addr at, std::uint8_t value) { timers.write(Mcs51::kSpecial + at, 1, value); }
};

constexpr Addr kTcon = 0x88, kTmod = 0x89, kTl0 = 0x8A, kTl1 = 0x8B, kTh0 = 0x8C, kTh1 = 0x8D, kIe = 0xA8, kIp = 0xB8;

TEST(mcs51_timers_count_cycles) {
    Timed rig;             // all its instructions are NOPs, of a cycle each
    rig.set(kTmod, 0x21);  // timer 0 with 16 bits, timer 1 with 8 that begin again
    rig.set(kTh0, 0xFF);
    rig.set(kTl0, 0xF0);
    rig.set(kTh1, 0xFC);
    rig.set(kTl1, 0xFE);
    rig.run(5);
    CHECK(rig.special(kTl0) == 0xF0 && rig.special(kTl1) == 0xFE);  // they stand still
    CHECK(!rig.timers.until_overflow());
    rig.set(kTcon, 0x50);
    CHECK(rig.timers.until_overflow() == 2);
    rig.run(1);
    CHECK(rig.special(kTl0) == 0xF1 && rig.special(kTl1) == 0xFF && rig.special(kTcon) == 0x50);
    rig.run(1);
    CHECK(rig.special(kTl1) == 0xFC && rig.special(kTcon) == 0xD0);  // TF1
    rig.run(14);
    CHECK(rig.special(kTh0) == 0 && rig.special(kTl0) == 0 && rig.special(kTcon) == 0xF0);  // TF0
    CHECK(rig.special(kTl1) == 0xFE);                                                       // 14 is 3 times 4 and 2

    rig.set(kTcon, 0);
    rig.set(kTmod, 0);  // 13 bits
    rig.set(kTh0, 0x01);
    rig.set(kTl0, 0x1F);
    rig.set(kTcon, 0x10);
    rig.run(1);
    CHECK(rig.special(kTh0) == 0x02 && rig.special(kTl0) == 0 && rig.special(kTcon) == 0x10);
    CHECK(throws<UnmappedOffset>([&] { rig.set(kTmod, 0x05); }));  // what comes in at a pin
    rig.set(0x90, 0x5A);
    CHECK(rig.others.bytes[Mcs51::kSpecial + 0x90] == 0x5A && rig.special(0x90) == 0x5A);
}

TEST(mcs51_timers_interrupt) {
    Timed rig;
    rig.put(0x0B, {0x05, 0x30, 0x32});  // INC 30; RETI
    rig.put(0x1B, {0x05, 0x31, 0x32});  // INC 31; RETI
    rig.set(kTmod, 0x22);
    rig.set(kTl0, 0xFE);
    rig.set(kTl1, 0xFE);
    rig.set(kTcon, 0x50);
    rig.run(4);
    CHECK(rig.cpu.ram()[0x30] == 0 && rig.special(kTcon) == 0xF0);  // nothing is allowed
    rig.set(kIp, 0x08);
    rig.set(kIe, 0x8A);
    CHECK(rig.timers.highest()->vector == 0x1B && rig.timers.highest()->level == 1);
    rig.run(3);
    CHECK(rig.cpu.ram()[0x31] == 1 && rig.cpu.ram()[0x30] == 0 && rig.special(kTcon) == 0x70);  // taken, TF1 is gone
    rig.run(8);
    CHECK(rig.cpu.ram()[0x30] == 1 && rig.special(kTcon) == 0x50);
}

TEST(mcs51_lines_interrupt) {
    Timed rig;
    rig.set(kIe, 0x85);
    rig.timers.set_line(0, true);
    CHECK(rig.timers.highest()->vector == 0x03);
    rig.timers.accept(0x03);
    CHECK(rig.timers.highest());  // as long as the line says so
    rig.timers.set_line(0, false);
    CHECK(!rig.timers.highest());

    rig.set(kTcon, 0x04);  // IT1: line 1 by its edge
    rig.timers.set_line(1, true);
    rig.timers.set_line(1, false);
    CHECK(rig.timers.highest()->vector == 0x13 && rig.special(kTcon) == 0x0C);
    rig.timers.accept(0x13);
    CHECK(!rig.timers.highest() && rig.special(kTcon) == 0x04);
    rig.set(kIe, 0x05);  // without the bit for all
    rig.timers.set_line(0, true);
    CHECK(!rig.timers.highest());
}

struct Nothing final : Device {
    const char* name() const override { return "nothing"; }
    std::uint32_t read(Addr offset, unsigned /*size*/) override { throw UnmappedOffset(name(), offset); }
    void write(Addr offset, unsigned /*size*/, std::uint32_t /*value*/) override {
        throw UnmappedOffset(name(), offset);
    }
};

TEST(mcs51_what_is_not_there) {
    Rig left_out({0xA5});
    left_out.cpu.run(1);
    CHECK(left_out.diag.stopped());

    Diagnostics diag;
    Nothing nothing;
    Bytes program(Mcs51::kProgramSize);
    program[0] = 0xE0;  // MOVX A, @DPTR
    Mcs51 cpu(program, nothing, diag);
    cpu.run(1);
    CHECK(diag.stopped());
    CHECK(throws<std::logic_error>([&] { Mcs51(ByteSpan(program).first(0x8000), nothing, diag); }));
}

}  // namespace

}  // namespace vitaemu
