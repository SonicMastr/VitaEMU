// The processor of the syscon: a Renesas 78K0R.
//
// It reads its flash and RAM directly and everything else through a Bus, so that a
// register nobody modelled stops the run. The register banks, PSW, SP, ES, CS and PMC
// are at their addresses in memory too. What the manual forbids or leaves out stops the
// run. docs/hardware/k0r.md has the rules and where they come from.
//
// A stop report gives the address of the instruction and never what the flash holds.
#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>

#include "common/bytes.h"
#include "core/bus.h"
#include "core/cpu.h"
#include "core/diagnostics.h"
#include "core/state.h"

namespace vitaemu {

struct K0rInsn;

struct K0rInterrupt {
    std::uint16_t vector = 0;
    unsigned level = 0;  // 0 is the most urgent, 3 the least
};

class K0rInterruptController {
public:
    virtual ~K0rInterruptController() = default;
    virtual bool pending() const = 0;                         // some request is not masked
    virtual std::optional<K0rInterrupt> highest() const = 0;  // of those: lowest level, then lowest vector
    virtual void accept(std::uint16_t vector) = 0;            // the processor takes it: clear the request
};

class K0rCpu : public Cpu {
public:
    static constexpr std::uint32_t kFlashSize = 0x40000, kRamBase = 0xFCF00, kRamSize = 0x3000;

    // Throws std::logic_error for another size of flash or RAM. All four must outlive it.
    K0rCpu(ByteSpan flash, std::span<std::uint8_t> ram, Bus& registers, Diagnostics& diagnostics);

    // Runs whole instructions until max_cycles clocks are reached: at least one, unless
    // it is asleep. A skipped instruction belongs to the skip; entering an interrupt
    // stands for an instruction here, but instructions() does not count it.
    RunResult run(std::uint64_t max_cycles) override;
    void set_irq(unsigned line, bool level) override;  // std::logic_error: see set_interrupts
    void reset() override;
    std::uint32_t pc() const override { return pc_; }
    void set_pc(std::uint32_t pc) { pc_ = pc; }
    void set_interrupts(K0rInterruptController* controller) { interrupts_ = controller; }
    // For a controller whose registers were written: none is taken before the next instruction.
    void hold_interrupts() { hold_ = true; }
    // Code that is not ours to run: reaching `entry` runs `call` and returns to the caller.
    // It takes no clocks and counts as no instruction. A stop in `call` ends the run.
    void set_rom_call(std::uint32_t entry, std::function<void()> call) {
        rom_entry_ = entry;
        rom_call_ = std::move(call);
    }

    // Of the selected bank: 0 X, 1 A, 2 C, 3 B, 4 E, 5 D, 6 L, 7 H.
    std::uint8_t reg(unsigned n) const { return ram_[bank_ + (n & 7)]; }
    void set_reg(unsigned n, std::uint8_t value) { ram_[bank_ + (n & 7)] = value; }
    std::uint8_t psw() const { return psw_; }
    void set_psw(std::uint8_t value);
    std::uint16_t sp() const { return sp_; }
    void set_sp(std::uint16_t value) { sp_ = value & 0xFFFE; }
    std::uint8_t es() const { return es_; }
    void set_es(std::uint8_t value) { es_ = value & 0x0F; }
    std::uint8_t cs() const { return cs_; }
    void set_cs(std::uint8_t value) { cs_ = value & 0x0F; }
    std::uint8_t pmc() const { return pmc_; }
    std::uint64_t instructions() const { return instructions_; }
    std::uint64_t cycles() const { return cycles_; }
    bool sleeping() const { return sleeping_; }
    void state(State& s);  // asleep; without flash and RAM, which are not its own
    bool reset_requested() const { return reset_requested_; }  // it met FF, which resets the chip

private:
    friend struct K0rOps;  // the bodies in k0r_insn.inc

    void step();
    void run_rom_call();
    bool take_interrupt();
    void fail(const char* kind, const std::string& detail);
    std::uint8_t fetch();
    // The instruction at next_, its prefix taken off. nullptr after a failure, and for FF.
    const K0rInsn* decode(bool& prefix);
    void skip(bool when);  // SKC and the like: passes over the next instruction

    // Data. After a failure reads give 0 and writes do nothing: the run has ended.
    std::uint8_t read8(std::uint32_t addr);
    std::uint16_t read16(std::uint32_t addr);
    void write8(std::uint32_t addr, std::uint8_t value);
    void write16(std::uint32_t addr, std::uint16_t value);
    std::uint32_t bus_read(std::uint32_t addr, unsigned size);
    void bus_write(std::uint32_t addr, unsigned size, std::uint32_t value);
    // Where the data is: a 16-bit base and what is added to it, in 0xF0000 or behind ES.
    std::uint32_t data_address(std::uint32_t base, std::uint32_t offset);

    std::uint32_t vector(std::uint32_t entry) const { return flash_[entry] | static_cast<std::uint32_t>(flash_[entry + 1]) << 8; }

    void push16(std::uint16_t value);
    std::uint16_t pop16();
    // Four bytes: next_, and on top of it PSW or 0.
    void push_pc(std::uint8_t top);
    std::uint32_t pop_pc(std::uint8_t* top = nullptr);
    bool stack_in_ram(std::uint32_t low, unsigned size);

    std::span<const std::uint8_t> flash_;
    std::span<std::uint8_t> ram_;
    Bus& bus_;
    Diagnostics& diag_;
    K0rInterruptController* interrupts_ = nullptr;
    std::uint32_t rom_entry_ = 0;
    std::function<void()> rom_call_;

    std::uint32_t pc_ = 0;
    std::uint32_t bank_ = 0;  // offset of the selected bank in RAM
    std::uint16_t sp_ = 0;
    std::uint8_t psw_ = 0, es_ = 0, cs_ = 0, pmc_ = 0;
    bool sleeping_ = false, reset_requested_ = false, failed_ = false;
    bool hold_ = false;  // no interrupt before the next instruction
    std::uint64_t instructions_ = 0, cycles_ = 0;

    // The instruction being executed.
    std::uint32_t next_ = 0;    // where the next byte of code is, in the end the next instruction
    std::uint8_t op_ = 0;       // its opcode, in whichever map
    bool prefix_ = false;       // behind ES:
    bool from_flash_ = false;   // read data from flash
    unsigned extra_clocks_ = 0;
};

}  // namespace vitaemu
