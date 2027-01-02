// An 8051 (Intel's MCS-51), as the console's radio chip has one in each of its radios. What its instructions name is
// here: the accumulator, B, the status word, both pointers, the register that lets it sleep and 256 bytes of memory.
// The other special function registers, its external memory and its interrupt controller are somebody else's.
// Instructions and their machine cycles are those of Intel's MCS-51 Programmer's Guide and Instruction Set.
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>

#include "common/bytes.h"
#include "core/cpu.h"
#include "core/device.h"
#include "core/diagnostics.h"

namespace vitaemu {

struct Mcs51Interrupt {
    std::uint16_t vector = 0;
    unsigned level = 0;  // the higher, the more urgent; below 8
};

class Mcs51InterruptController {
public:
    virtual ~Mcs51InterruptController() = default;
    virtual std::optional<Mcs51Interrupt> highest() = 0;  // of what is asked for and allowed
    virtual void accept(std::uint16_t vector) = 0;        // the processor takes it
};

class Mcs51 final : public Cpu {
public:
    static constexpr std::size_t kProgramSize = 0x1'0000, kRamSize = 0x100;
    // Of what is around it, the external memory is at 0, and special function register n at kSpecial + n.
    static constexpr Addr kSpecial = 0x1'0000;

    // Throws std::logic_error for another size of the program. All must outlive it.
    Mcs51(ByteSpan program, Device& around, Diagnostics& diagnostics);

    // In machine cycles; at least one instruction, unless it is asleep.
    RunResult run(std::uint64_t max_cycles) override;
    void set_irq(unsigned line, bool level) override;  // std::logic_error: see set_interrupts
    void reset() override;
    std::uint32_t pc() const override { return pc_; }
    void set_pc(std::uint16_t pc) { pc_ = pc; }
    void set_interrupts(Mcs51InterruptController* controller) { interrupts_ = controller; }
    // For a controller whose registers were written: none is taken before the next instruction.
    void hold_interrupts() { hold_ = true; }

    std::uint8_t a() const { return a_; }
    void set_a(std::uint8_t value) { a_ = value; }
    std::uint8_t b() const { return b_; }
    void set_b(std::uint8_t value) { b_ = value; }
    std::uint8_t sp() const { return sp_; }
    std::uint16_t dptr() const { return dptr_; }
    void set_dptr(std::uint16_t value) { dptr_ = value; }
    std::uint8_t psw() const;
    void set_psw(std::uint8_t value) { psw_ = value; }
    std::span<std::uint8_t, kRamSize> ram() { return ram_; }
    // Until an interrupt is taken: its program's doing, or somebody else's.
    void sleep() { power_ |= kIdle; }
    bool sleeping() const { return power_ & kIdle; }

    // Its clock, in machine cycles since the reset. Whoever lets it sleep says how long.
    std::uint64_t now() const { return now_; }
    void pass(std::uint64_t cycles) { now_ += cycles; }

private:
    enum Power : std::uint8_t { kIdle = 1u << 0, kPowerDown = 1u << 1 };
    enum Flag : std::uint8_t { kParity = 1u << 0, kOverflow = 1u << 2, kHalf = 1u << 6, kCarry = 1u << 7 };

    // Where an operand is: in the memory inside, or with an address that an instruction gave it ("direct"), which from
    // 80 on means the special function registers.
    struct Place {
        std::uint8_t at = 0;
        bool direct = false;
    };

    void step();
    void execute(std::uint8_t op);
    void with_operand(std::uint8_t op);  // the rows of the table of instructions from its fifth column on
    void on_bit(std::uint8_t op);
    void on_direct(std::uint8_t op);
    void elsewhere(std::uint8_t op);  // jumps, and the memories outside
    bool take_interrupt();
    void fail(const char* kind, const std::string& detail);

    std::uint8_t fetch() { return program_[pc_++]; }
    std::uint16_t fetch16();
    std::uint8_t r(unsigned n) const { return ram_[(psw_ & 0x18) + n]; }
    Place operand(std::uint8_t op);        // of the columns 5 to F
    std::uint8_t source(std::uint8_t op);  // likewise, and column 4: what follows
    std::uint8_t get(Place place);
    void put(Place place, std::uint8_t value);
    Place direct() { return {fetch(), true}; }
    std::uint8_t special(std::uint8_t at);
    void set_special(std::uint8_t at, std::uint8_t value);
    std::uint8_t outside(Addr address);
    void set_outside(Addr address, std::uint8_t value);
    std::uint16_t page_address(unsigned n);  // of @Rn, with what port 2 says

    struct Bit {
        Place byte;
        std::uint8_t mask = 0;
    };
    Bit bit();
    bool test(Bit bit) { return get(bit.byte) & bit.mask; }
    void change(Bit bit, bool value);

    bool flag(Flag flag) const { return psw_ & flag; }
    void set_flag(Flag flag, bool value) { psw_ = static_cast<std::uint8_t>((psw_ & ~flag) | (value ? flag : 0)); }
    void add(std::uint8_t value, bool carry);
    void subtract(std::uint8_t value);
    void adjust();
    void multiply();
    void divide();

    void push(std::uint8_t value) { ram_[++sp_] = value; }
    std::uint8_t pop() { return ram_[sp_--]; }
    void call(std::uint16_t target);
    void come_back();
    void branch(bool when);

    const ByteSpan program_;
    Device& around_;
    Diagnostics& diag_;
    Mcs51InterruptController* interrupts_ = nullptr;
    std::array<std::uint8_t, kRamSize> ram_{};
    std::uint16_t pc_ = 0, at_ = 0, dptr_ = 0;  // at_: of the instruction under way
    std::uint8_t a_ = 0, b_ = 0, psw_ = 0, sp_ = 7, power_ = 0;
    std::uint8_t serving_ = 0;  // the levels whose interrupts are not over, a bit each
    bool hold_ = false;
    std::uint64_t now_ = 0;
};

}  // namespace vitaemu
