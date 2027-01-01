// One ARM processor core (Cortex-A9), run by Unicorn's translator.
//
// Nothing of Unicorn shows here: only src/cpu/arm includes its header.
#pragma once

#include <array>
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
    std::optional<Addr>
        line;  // Code: physical address of a 32-byte line; Translations: virtual address of a page; none: everything
};

// How the code of an instruction is written. Of a Thumb instruction in two halves the first one is on top.
enum class ArmCode { Arm, Thumb16, Thumb32 };

class ArmWaits;

struct ArmInstruction {
    std::uint32_t code = 0;
    ArmCode written = ArmCode::Arm;
    std::uint32_t address = 0;
    bool privileged = false;
    const std::uint8_t* page = nullptr;  // the 4 KiB of code it is in; null if a device answers there
    const ArmWaits* waits = nullptr;     // set_waits
};

// What an instruction takes whenever the core comes to it, also when its condition fails, in parts of a
// clock (ArmCore::kParts), 1 to 4095, or ArmCore::hinted of that. Asked when the code is translated. It may go by the
// code around the instruction and by nothing else; when only that changes, the answer may stay as it was.
using ArmCost = unsigned (*)(const ArmInstruction& at);

// A place where the program did not just go on to the next instruction, or could have: what a core remembers
// of it (ArmCore::set_watch). Bit 0 of an address is 1 for Thumb code.
struct ArmWay {
    enum class Kind : std::uint8_t {
        None,
        Branch,
        Indirect,
        Barrier,
        Exception
    } kind = Kind::None;  // Branch: to an address in the instruction
    bool link = false;    // it leaves a return address
    bool wide = false;    // a Thumb instruction in two halves
    bool taken = false;   // its condition held
    std::uint8_t exception =
        0;  // 1 undefined instruction, 2 svc, 3 prefetch abort, 4 data abort, 5 IRQ, 6 FIQ, 7 bkpt, 13 smc
    std::uint32_t from = 0;   // the instruction; of an exception: where the program was to go on
    std::uint32_t to = 0;     // where it went on; of a Branch that was not taken: where it leads
    std::uint32_t space = 0;  // CONTEXTIDR
    bool operator==(const ArmWay&) const = default;
};
struct ArmWays {
    std::array<ArmWay, 32> all;
    unsigned last = 0;  // which of them is; the one after it is the oldest
    bool on = false;    // more are to come
};

class ArmCaches;
struct ArmHint;

// Memory that a debugger wants to be told of, by virtual addresses.
struct ArmWatched {
    std::uint32_t from = 0, size = 0;
    bool reads = false, writes = false;
    bool operator==(const ArmWatched&) const = default;
};
// Where a core is that a debugger may want to stop: at an instruction, or at one that is about to touch
// what is watched.
struct ArmStopped {
    enum class Why : std::uint8_t { Place, Read, Write } why = Why::Place;
    std::uint32_t pc = 0;       // the instruction
    std::uint32_t address = 0;  // what it is about to touch, or itself
};

// The one lock of a machine whose cores run on more than one thread. A core goes in as it begins to run translated code
// and comes out of it; from there it enters for what it asks of others, and leaves again.
struct ArmGate {
    ArmGate() = default;
    virtual ~ArmGate() = default;
    ArmGate(const ArmGate&) = delete;
    ArmGate& operator=(const ArmGate&) = delete;
    ArmGate(ArmGate&&) = delete;
    ArmGate& operator=(ArmGate&&) = delete;
    virtual void enter(unsigned core) = 0;
    virtual void leave(unsigned core) = 0;
    virtual void go_in() = 0;
    virtual void come_out() = 0;
};

class ArmCore : public Cpu {
public:
    static constexpr unsigned kParts = 8;

    // Cortex-A9; index 0-3 is the core number. `with` is one that has not run yet: the two have the
    // same memory then, and share the code that is translated, which is one thing for all of them:
    // what one drops of it, all drop. `code_memory` is how many bytes of the host's it may fill before
    // all of it is dropped, 0 the translator's own choice (1 GiB); a run is the same with any.
    ArmCore(unsigned index, Bus& bus, Diagnostics& diag, ArmCore* with = nullptr, std::uint32_t code_memory = 0);
    ~ArmCore() override;
    ArmCore(const ArmCore&) = delete;
    ArmCore& operator=(const ArmCore&) = delete;
    ArmCore(ArmCore&&) = delete;
    ArmCore& operator=(ArmCore&&) = delete;

    // Cores that do not share their code can run at the same time in the same memory, each on a thread: all of them
    // have to be told before the first run. False, and then can_be_parallel is too: not in this build.
    bool set_parallel();
    static bool can_be_parallel();
    // Who runs a core has the lock, and the core lets go of it while it is in translated code. One that is `apart` is
    // run by somebody who does not have it: then it enters for whatever it asks of others, and runs of it only
    // begin and end by themselves. null: there is one thread. Between two runs.
    void set_gate(ArmGate* gate, bool apart);

    // Gives the core direct access to RAM the bus also maps at `base`. Call for every
    // RAM mapping of the ARM bus before the first run. Everything not mapped this way
    // goes to the bus. base and size are multiples of 4 KiB; std::logic_error if not,
    // if the range overlaps an earlier one, or after the first run.
    void map_ram(Addr base, std::uint8_t* host, std::size_t size);

    // Runs until `clocks` has gone up by so many: with no cost set, that is as many instructions. The
    // instruction with which it does is the last, and may take longer than was left. The result's
    // cycles are the instructions executed. A conditional one that is skipped counts.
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
    RunResult run(std::uint64_t clocks) override;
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
    void reset() override;      // secure SVC, ARM state, pc 0
    std::uint32_t pc() const override;
    std::uint32_t reg(unsigned n) const;  // r0-r15, as the current mode sees them
    // Writing r15 sets where the core runs next; bit 0 chooses Thumb state, as bx does.
    void set_reg(unsigned n, std::uint32_t value);
    std::uint32_t cpsr() const;
    // Completed since construction. Asked from inside a run (by a device the core is
    // accessing), it counts the instructions before the one making the access.
    std::uint64_t instructions() const;
    // How many of the core's clocks that took. set_cost says what an instruction takes, null a clock
    // each, from the next run on, for all cores that share their code (each is to be told); and how many
    // clocks a read of a device takes besides, from now on. Without it, they are null and 0. The private
    // devices of the processor, at 0x1Axxxxxx, answer at once, and nobody waits for a write.
    // Both may be called by a device the core is accessing.
    void set_cost(ArmCost each, unsigned device_read);
    std::uint64_t clocks() const;
    // The caches that all cores with this one's code go through from the next run on, each with its own
    // index; null for none. What an access, a fetch or a branch takes there comes on top of the cost, and
    // an answer of the cost may have the hint of `hinted` with it. Data are never late, only the time is.
    // They stay the caller's. A run may end with a wait and no instruction: with a result of 0 cycles.
    void set_caches(ArmCaches* caches);
    // What it waits is learnt while it has caches, and is there for the ArmCost otherwise. Of all cores that share
    // their code, from the next run on; null for none.
    void set_waits(ArmWaits* waits);
    // From the next run on, all cores with this one's code can remember their last branches and tell of
    // floating-point flags. It costs a little at every branch and every such instruction.
    void set_watch(bool on);
    // This core forgets its branches and begins to remember, or stops and keeps what it has. An exception
    // stops it too, and is the last one then. Nothing is remembered before the first call.
    void watch_ways(bool on);
    ArmWays ways() const;
    // on_float is told after each instruction that leaves one of these flags of the FPSCR (0x0800009F) set,
    // from inside run; 0: never. The answer: those that are set already, of which nobody is told. Both this
    // and watch_ways may be called by a device the core is accessing, and from on_float.
    std::uint32_t watch_float(std::uint32_t flags);
    std::function<void(std::uint32_t flags)> on_float;
    // For what the bus does not answer. True: it has been dealt with, a read has `value` for its result (a write
    // comes with what was to be written), and the core goes on. Without it, and for false, the run stops.
    std::function<bool(const BusFault& what, std::uint32_t& value)> on_unanswered;
    // For a debugger. All cores with this one's code ask on_stop, their own, before the instructions at these virtual
    // addresses, and this one alone before it touches what is watched. True: the run ends there, the instruction has
    // done nothing and does not count. on_stop is called from inside run and may only look at the core. The code at
    // other places is as it is without any, but a change drops all that is translated. Not from inside a run.
    void set_stops(std::vector<std::uint32_t> places);
    void watch_memory(const std::vector<ArmWatched>& all);
    std::function<bool(const ArmStopped&)> on_stop;
    // One instruction, whatever it takes, and no interrupt before it. At a stop on_stop is asked all the same.
    RunResult step();
    // Told when an instruction is about to go to the guest's vectors because of an undefined instruction, an abort
    // or bkpt: the registers are still those of whoever ran it. Called from inside run, as on_stop, and as from
    // there `end_run` may be called: the run then ends in the guest's vector.
    struct Fault {
        enum class Why : std::uint8_t { Undefined, Fetch, Data, Bkpt } why = Why::Undefined;
        std::uint32_t pc = 0, address = 0;  // address: what could not be reached
    };
    std::function<void(const Fault&)> on_fault;
    // The floating-point registers d0 to d31 and the FPSCR.
    std::uint64_t wide_reg(unsigned n) const;
    void set_wide_reg(unsigned n, std::uint64_t value);
    std::uint32_t fpscr() const;
    void set_fpscr(std::uint32_t value);
    void set_cpsr(std::uint32_t value);
    // Where a virtual address is for this core as it is now, by the tables of its world; nothing if nowhere.
    std::optional<std::uint32_t> physical(std::uint32_t address) const;
    // A cost with what ArmCaches goes by.
    static unsigned hinted(unsigned cost, const ArmHint& hint);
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
    bool reached_bus() const;   // the last run had an access that went to the bus
    bool halted() const;        // asleep at a wfi or a wfe, until a run finds what wakes it: see run
    bool secure() const;        // in the secure world: SCR.NS clear, or Monitor mode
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
