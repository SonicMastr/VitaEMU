// An ARM processor of architecture v5TE, as the console's radio chip has one (Marvell's own, "Feroceon"): ARM and Thumb
// code, interrupts, and of the system control coprocessor what a program without an MMU needs. Its memories are beside
// it and answer at once. What an instruction takes: docs/STANDINS.md, 425.
// Encodings and behaviour are those of the ARM Architecture Reference Manual, DDI 0100I.
#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <vector>

#include "core/bus.h"
#include "core/cpu.h"
#include "core/diagnostics.h"

namespace vitaemu {

class ArmV5 final : public Cpu {
public:
    struct Memory {
        std::uint32_t base = 0;
        std::span<std::uint8_t> bytes;
        bool writable = true;
        ByteSpan code;  // what it fetches there, if that is not what it reads: as many bytes. None: the same
    };
    enum Line : unsigned { kIrq, kFiq };
    enum Mode : std::uint8_t {
        kUser = 0x10,
        kFastInterrupt = 0x11,
        kInterrupt = 0x12,
        kSupervisor = 0x13,
        kAbort = 0x17,
        kUndefined = 0x1B,
        kSystem = 0x1F,
    };

    enum class Vectors : std::uint8_t { Low, High };  // at 0, or at 0xFFFF0000

    // All must outlive it. What is in none of the memories goes to the bus; what that does not answer stops the run.
    // `vectors` is what a pin of the processor says: where it begins. Its program can change that afterwards.
    ArmV5(std::vector<Memory> memories, Bus& peripherals, Diagnostics& diagnostics, Vectors vectors = Vectors::Low);

    // At least one instruction, unless it is asleep.
    RunResult run(std::uint64_t max_cycles) override;
    void set_irq(unsigned line, bool level) override;  // a Line; level-sensitive
    void reset() override;                             // to its first vector, in ARM code, with interrupts off
    std::uint32_t pc() const override { return pc_; }

    std::uint32_t reg(unsigned n) const { return n == 15 ? pc_ : r_.at(n); }  // as the current mode sees them
    void set_reg(unsigned n, std::uint32_t value);                            // 15: with bit 0 for Thumb code
    std::uint32_t cpsr() const;
    void set_cpsr(std::uint32_t value);
    std::uint32_t spsr() const { return spsr_[bank()]; }
    std::uint64_t instructions() const { return instructions_; }
    std::uint64_t cycles_so_far() const { return cycles_; }  // in this run, or the one before
    std::uint32_t last_trap() const { return trap_; }        // where the last SWI was
    bool sleeping() const { return asleep_ && !lines_; }
    void end_run() { ends_ = true; }  // a device wants somebody to look: run returns after this instruction

private:
    enum Bank : unsigned { kUserBank, kFiqBank, kIrqBank, kSupervisorBank, kAbortBank, kUndefinedBank, kBanks };
    enum Vector : std::uint32_t { kToUndefined = 0x04, kToSupervisor = 0x08, kToIrq = 0x18, kToFiq = 0x1C };

    static Bank bank_of(unsigned mode);
    Bank bank() const { return bank_of(mode_); }
    std::uint32_t vectors() const;
    void enter(Mode mode, Vector vector, std::uint32_t link);
    void switch_to(unsigned mode);
    std::uint32_t& user_reg(unsigned n);  // as user mode sees it

    void step();
    bool holds(unsigned condition) const;
    void arm(std::uint32_t i);
    void unconditional(std::uint32_t i);
    void thumb(std::uint16_t i);
    void undefined();

    std::uint32_t shifted(std::uint32_t i, bool& carry) const;  // the second operand: a register, shifted
    void data_processing(std::uint32_t i, std::uint32_t operand, bool carry);
    std::uint32_t add(std::uint32_t a, std::uint32_t b, bool carry, bool flags);
    void set_nz(std::uint32_t value);
    void multiply(std::uint32_t i);
    void multiply_halves(std::uint32_t i);
    void saturating(std::uint32_t i);
    std::uint32_t saturated(std::int64_t value);
    void miscellaneous(std::uint32_t i);
    void move_to_status(std::uint32_t i, std::uint32_t value);
    void swap(std::uint32_t i);
    void load_store(std::uint32_t i);
    void load_store_small(std::uint32_t i);  // halfwords, signed ones and pairs
    void load_store_many(std::uint32_t i);
    void coprocessor(std::uint32_t i);

    void branch(std::uint32_t target);  // stays in ARM or Thumb code
    void jump(std::uint32_t target);    // bit 0 says which it is to be

    const Memory* memory(std::uint32_t address, unsigned size);
    std::uint32_t read(std::uint32_t address, unsigned size);  // 0 once the run has stopped
    std::uint32_t read_word(std::uint32_t address);            // turned, if the address is not a word's
    void write(std::uint32_t address, unsigned size, std::uint32_t value);
    void stop(const char* kind, const std::string& detail);
    void tell();

    std::vector<Memory> memories_;
    std::size_t last_ = 0;  // where the access before this one went
    Bus& bus_;
    Diagnostics& diag_;
    Vectors at_reset_;

    std::array<std::uint32_t, 16> r_{};  // r_[15] is only the PC as an operand reads it
    std::uint32_t pc_ = 0;               // of the instruction being executed, or of the next one
    std::uint32_t next_ = 0;             // where the one being executed goes on
    bool n_ = false, z_ = false, c_ = false, v_ = false, q_ = false;
    bool irq_off_ = true, fiq_off_ = true, thumb_ = false;
    std::uint8_t mode_ = kSupervisor;
    std::array<std::array<std::uint32_t, 2>, kBanks> banked_{};  // r13 and r14 of the modes it is not in
    std::array<std::uint32_t, 5> other_high_{};                  // r8 to r12: FIQ mode's, or while in it the others'
    std::array<std::uint32_t, kBanks> spsr_{};
    std::uint32_t control_ = 0, trap_ = 0;

    unsigned lines_ = 0;
    bool asleep_ = false, ends_ = false;
    std::uint64_t cycles_ = 0, instructions_ = 0, reported_ = 0;
};

}  // namespace vitaemu
