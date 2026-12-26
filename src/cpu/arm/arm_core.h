// One ARM processor core (Cortex-A9), run by Unicorn's translator.
//
// Nothing of Unicorn shows here: only src/cpu/arm includes its header.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "core/bus.h"
#include "core/cpu.h"
#include "core/diagnostics.h"

namespace vitaemu {

enum class ArmLine { Irq, Fiq };

// Something a guest invalidates: translated code, or address translations.
struct ArmMaintenance {
    enum class What { Code, Translations } what = What::Code;
    std::optional<Addr> line;  // Code only: physical address of a 32-byte line; none: everything
};

class ArmCore : public Cpu {
public:
    // Cortex-A9; index 0-3 is the core number. `with` is one that has not run yet: the two have the
    // same memory then, and share the code that is translated, which is one thing for all of them:
    // what one drops of it, all drop. `code_memory` is how many bytes of the host's it may fill before
    // all of it is dropped, 0 the translator's own choice (1 GiB); a run is the same with any.
    ArmCore(unsigned index, Bus& bus, Diagnostics& diag, ArmCore* with = nullptr, std::uint32_t code_memory = 0);
    ~ArmCore() override;
    ArmCore(const ArmCore&) = delete;
    ArmCore& operator=(const ArmCore&) = delete;

    // Gives the core direct access to RAM the bus also maps at `base`. Call for every
    // RAM mapping of the ARM bus before the first run. Everything not mapped this way
    // goes to the bus. base and size are multiples of 4 KiB; std::logic_error if not,
    // if the range overlaps an earlier one, or after the first run.
    void map_ram(Addr base, std::uint8_t* host, std::size_t size);

    // cycles = instructions executed: max_instructions, or fewer. A conditional one
    // that is skipped counts.
    // An access the bus does not answer stops the run through Diagnostics ("bus
    // fault"). Code is only ever fetched from RAM given to map_ram. When a run stops
    // during a device access (a bus fault, or the device stopping the run), that
    // instruction is not counted and pc stays on it; what it had already done is not
    // undone.
    //
    // Exceptions the guest causes (undefined instruction, svc, smc, an abort from its
    // own page tables, an interrupt) go to the guest's vectors and are not stops. An
    // instruction that takes one counts as one instruction; taking an interrupt counts
    // as none. Sixteen exceptions in a row with no instruction run between them (a
    // vector that cannot be fetched through the guest's own page tables) stop the run
    // through Diagnostics ("exception loop").
    //
    // An access to a system register that is not modelled (docs/hardware/cortex-a9.md
    // says which coordinates) stops the run through Diagnostics ("unmodelled system
    // register"), with pc on that instruction and the instruction not counted.
    //
    // After wfi the result is Sleep (the wfi is counted), and stays Sleep, with nothing
    // run, until a run finds an interrupt line high, masked or not. The lines are
    // looked at when the core is run, not when they change: one raised and lowered
    // again between two runs wakes nothing. wfe does the same unless the event register
    // is set, which it then clears instead; that sleep ends at a run that finds the
    // register set (see signal_event) or a line high that CPSR does not mask.
    RunResult run(std::uint64_t max_instructions) override;
    // As run(count), and then on until the guest's code branches, but not for more than `most` in
    // all. The translator makes a copy of a stretch of code for every place where a run ends in its
    // middle, so turns that need no exact end are better ended here. Where that is depends on the
    // guest's code alone, not on what has been translated or run before.
    RunResult run_to_branch(std::uint64_t count, std::uint64_t most);
    // 0 = IRQ, 1 = FIQ. Level-sensitive: a line held high is taken whenever the guest
    // has it unmasked, before the next instruction, also when it is raised from inside
    // this core's run (by a device the core is writing to).
    void set_irq(unsigned line, bool level) override;
    // Sets the event register: what a sev on any core does to this one. A core asleep at
    // a wfe goes on at its next run, and the register is clear again. Returns whether it
    // is asleep at one.
    bool signal_event();
    bool awaits_event() const;  // asleep at a wfe
    void reset() override;                             // secure SVC, ARM state, pc 0
    std::uint32_t pc() const override;
    std::uint32_t reg(unsigned n) const;  // r0-r15, as the current mode sees them
    // Writing r15 sets where the core runs next; bit 0 chooses Thumb state, as bx does.
    void set_reg(unsigned n, std::uint32_t value);
    std::uint32_t cpsr() const;
    // Completed since construction. Asked from inside a run (by a device the core is
    // accessing), it counts the instructions before the one making the access.
    std::uint64_t instructions() const;
    // How many of the core's clocks that took, as the costs were at the time. set_cost says what an
    // instruction takes, and as how many instructions a read of a device counts besides (1 and 0
    // without it). The private devices of the processor, at 0x1Axxxxxx, answer at once, and nobody
    // waits for a write. A run is shorter by the instructions it waited for.
    // Both may be called by a device the core is accessing.
    void set_cost(unsigned clocks_each, unsigned device_read);
    std::uint64_t clocks() const;
    unsigned index() const;

    // Drops it on this core. More than was asked for may go. Not from inside this core's
    // own run, and code not from inside that of a core it shares it with.
    void apply(const ArmMaintenance& maintenance);
    // The guest invalidated something for every core. This core has dealt with its own
    // copy. Called from inside run, between two instructions; the same rule as for
    // on_trace: no call back into this core's run or reset.
    std::function<void(const ArmMaintenance&)> on_shared_maintenance;
    // Checking mode: every run starts with no translated code and no address translations.
    // Slow. A guest that runs differently with it depends on something the core did not
    // drop.
    void set_fresh(bool on);

    // For a device this core is accessing: the run ends after the current instruction,
    // with Budget. std::logic_error when the core is not running.
    void end_run();

    bool stays_asleep() const;  // it is asleep, and `run` would find nothing that ends that
    bool halted() const;  // asleep at a wfi or a wfe, until a run finds what wakes it: see run
    bool secure() const;  // in the secure world: SCR.NS clear, or Monitor mode
    // A system register by its coprocessor coordinates (mrc pCP, OPC1, rt, cCRN, cCRM,
    // OPC2). `secure_bank` picks the world's copy of a banked register; for one that is
    // not banked both give the same. std::logic_error for coordinates the model has no
    // register at, or a register with nothing to read (a write-only operation).
    std::uint32_t sysreg(unsigned cp, unsigned opc1, unsigned crn, unsigned crm, unsigned opc2, bool secure_bank) const;
    // Told, in words, when the core takes an exception, changes world, falls asleep or
    // wakes. Called from inside run; it must not call back into this core's run or reset.
    std::function<void(const std::string& what)> on_trace;
    // Called from inside run when the guest runs sev, which has already set this core's
    // own event register. The run ends after the sev (Budget), unless sev_ends_nothing is
    // called. The same rule as for on_trace: no call back into this core's run or reset.
    std::function<void()> on_sev;
    // From inside on_sev: nobody else has to be told before this core goes on, so the run does not end.
    void sev_ends_nothing();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace vitaemu
