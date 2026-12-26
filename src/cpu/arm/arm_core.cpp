#include "cpu/arm/arm_core.h"

#include <cstdio>
#include <deque>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#ifdef _MSC_VER
// Unicorn's platform.h defines a static usleep this file does not call. The warning
// is given at the end of the file, so it cannot be scoped to the include.
#pragma warning(disable : 4505)
#endif
#include <unicorn/unicorn.h>

#include "cpu/arm/arm_monitor.h"

namespace vitaemu {

namespace {

constexpr std::uint64_t kPage = 0x1000, kSpaceEnd = 0x1'0000'0000ull;
constexpr Addr kPrivate = 0x1A;  // the top byte of the processor's private devices
constexpr std::uint32_t kCpsrThumb = 0x20, kCpsrFiq = 0x40, kCpsrIrq = 0x80, kCpsrMode = 0x1F, kModeMonitor = 0x16;
// Exceptions taken one after another with no instruction run between them. A few can
// be real (an abort, then an interrupt at its vector); a guest whose vector cannot be
// fetched through its own page tables takes them for ever.
constexpr unsigned kExceptionLoop = 16;
constexpr std::uint32_t kLineMask = ~31u;  // an instruction cache line is 32 bytes

std::string hex8(std::uint32_t value) {
    char buf[16];
    std::snprintf(buf, sizeof buf, "%08x", value);
    return buf;
}

// A failure of Unicorn's own API: a bug here, not something the guest did.
void must(uc_err err, const char* what) {
    if (err != UC_ERR_OK)
        throw std::runtime_error(std::string("unicorn: ") + what + ": " + uc_strerror(err));
}

int reg_id(unsigned n) {
    if (n > 15)
        throw std::logic_error("ARM register number above 15");
    return n < 13 ? UC_ARM_REG_R0 + static_cast<int>(n) : n == 13 ? UC_ARM_REG_SP : n == 14 ? UC_ARM_REG_LR : UC_ARM_REG_PC;
}

}  // namespace

struct ArmCore::Impl {
    struct RamRange {
        Addr base = 0;
        std::uint8_t* host = nullptr;
        std::uint64_t size = 0;
    };
    struct Shared;
    // A stretch of the address space that is not RAM: accesses to it go to the bus.
    struct Gap {
        Shared* shared = nullptr;
        Addr base = 0;
    };
    // One instance of Unicorn, and the cores in it: they share what is translated.
    struct Shared {
        uc_engine* uc = nullptr;
        unsigned cores = 0;
        const Impl* selected = nullptr;  // whom Unicorn's functions are about
        Impl* runs = nullptr;
        std::vector<RamRange> ram;  // sorted by base
        std::deque<Gap> gaps;       // Unicorn holds pointers to these
        bool gaps_mapped = false;
        bool has_run = false;
        unsigned to_count = 0;  // of the cores: for as many the translated code is to count what it does
        bool counting = false;  // and it does
        ~Shared() {
            if (uc)
                uc_close(uc);
        }
    };
    // Unicorn calls back in the middle of a run: whoever was asked about meanwhile, it goes on with
    // the core that runs.
    struct Back {
        Shared& shared;
        explicit Back(void* user) : shared(*static_cast<Shared*>(user)) {}
        ~Back() { shared.runs->get(); }
        Back(const Back&) = delete;
        Back& operator=(const Back&) = delete;
        Impl& core() const { return *shared.runs; }
    };

    std::shared_ptr<Shared> shared;
    unsigned nth = 0;  // of its cores
    // The instance, with this core as the one that its functions are about.
    uc_engine* get() const {
        if (shared->selected != this) {
            must(uc_vita_select(shared->uc, nth), "select");
            shared->selected = this;
        }
        return shared->uc;
    }

    ArmCore* owner;
    unsigned index;
    Bus& bus;
    Diagnostics& diag;
    bool running = false;
    // Stopped at a wfi, which an interrupt line ends, or at a wfe, which an event or an
    // unmasked line ends.
    enum class Asleep { No, Interrupt, Event } asleep = Asleep::No;
    bool event = false;  // signalled from outside, not yet given to Unicorn's event register
    bool line[2] = {};
    bool fresh = false;   // set_fresh
    // Maintenance the guest did in the run in progress, dealt with once Unicorn has
    // returned: translated code cannot be dropped while it is running.
    struct Operation {
        ArmMaintenance what;
        bool here = false, shared = false;  // to be dropped on this core; to be told to the others
    };
    std::vector<Operation> operations;
    ArmMonitor monitor;
    std::string refused;  // what the guest asked of it that it does not do
    std::uint64_t taken = 0, interrupts = 0;  // exceptions, and those of them that are IRQ or FIQ
    bool to_count = false;  // the translated code is to count what it does
    bool cold = true;       // has not run since its reset
    std::uint64_t instructions = 0;
    unsigned cost = 1, read_cost = 0;          // set_cost
    std::uint64_t waited = 0;                  // for devices: as many clocks
    std::uint64_t settled = 0, settled_at = 0;  // the clocks of so many instructions, by earlier costs

    // The run in progress, or the last one. Unicorn counts the instructions.
    std::uint64_t budget = 0;
    std::uint64_t waited_now = 0;  // for devices: as long as so many instructions
    bool waits = false;
    std::uint64_t reported = 0;    // how many Diagnostics has been told about
    unsigned exceptions = 0;       // exceptions taken in a row, with no instruction between them,
    std::uint64_t exceptions_at = 0;  // ... when so many instructions had begun
    bool ended = false;          // a device asked for the run to end (end_run)
    bool sent_event = false;     // the guest ran sev: a stop was requested, for the host to pass it on
    bool dead = false;           // the run cannot go on: nothing more reaches the bus
    bool bad_fetch = false;      // the core tried to execute at fetch_pc, which is not RAM
    std::uint32_t fetch_pc = 0;
    // An exception from a device, held until Unicorn has returned. Optional, because to clear
    // and to look at an exception_ptr are calls into the C++ library, and every run does both.
    std::optional<std::exception_ptr> thrown;

    Impl(ArmCore* owner_, unsigned index_, Bus& bus_, Diagnostics& diag_, Impl* with, std::uint32_t code_memory) : owner(owner_), index(index_), bus(bus_), diag(diag_) {
        if (with) {
            if (with->shared->has_run)
                throw std::logic_error("ArmCore: a core that shares its code with one that has run");
            shared = with->shared;
            must(uc_vita_add_core(shared->uc, static_cast<int>(index)), "one more core");
            nth = shared->cores++;
            return;
        }
        shared = std::make_shared<Shared>();
        uc_engine*& uc = shared->uc;
        must(uc_open(UC_ARCH_ARM, UC_MODE_ARM, &uc), "open");
        must(uc_ctl_set_cpu_model(uc, UC_CPU_ARM_CORTEX_A9), "CPU model");
        if (code_memory)
            must(uc_ctl_set_tcg_buffer_size(uc, code_memory), "memory for code");
        must(uc_vita_system(uc, static_cast<int>(index)), "system mode");
        // No stop address: a run ends by its count, a sleep or a stop from here.
        must(uc_ctl_exits_enable(uc), "exits");
        must(uc_vita_set_trace(uc, &on_cpu_event, shared.get()), "trace");
        must(uc_vita_set_monitor(uc, &on_monitor, shared.get()), "performance monitor");
        uc_hook hook = 0;
        must(uc_hook_add(uc, &hook, UC_HOOK_MEM_FETCH_PROT | UC_HOOK_MEM_FETCH_UNMAPPED,
                         reinterpret_cast<void*>(&on_bad_fetch), shared.get(), 1, 0),
             "fetch hook");
        shared->cores = 1;
    }
    ~Impl() {
        if (!shared)
            return;
        count_code(false);
        if (shared->selected == this)
            shared->selected = nullptr;
        if (shared->runs == this)
            shared->runs = nullptr;
    }

    void count_code(bool on) {
        if (on != to_count)
            shared->to_count += on ? 1 : -1;
        to_count = on;
    }

    void set_counting(bool on) {
        if (on != shared->counting)
            must(uc_vita_count_code(get(), on), "count");
        shared->counting = on;
    }

    // A cold reset.
    void reset() {
        must(uc_vita_reset_core(get()), "reset");
        cold = true;
        for (int n = 0; n < 2; n++)
            if (line[n])
                must(uc_vita_set_line(get(), n, 1), "interrupt line");
        asleep = Asleep::No;
        event = false;
        monitor.reset();
        count_code(false);
    }

    ArmCounts counts() const {
        std::uint64_t n[UC_VITA_COUNTS] = {};
        must(uc_vita_counts(get(), n), "counts");
        ArmCounts c;
        c.instructions = owner->instructions();
        c.clocks = owner->clocks();
        c.exceptions = taken;
        c.interrupts = interrupts;
        c.returns = n[UC_VITA_COUNT_RETURNS];
        c.contexts = n[UC_VITA_COUNT_CONTEXTS];
        c.loads = n[UC_VITA_COUNT_LOADS];
        c.stores = n[UC_VITA_COUNT_STORES];
        c.accesses = n[UC_VITA_COUNT_ACCESSES];
        c.immediate_branches = n[UC_VITA_COUNT_IMMEDIATE_BRANCHES];
        c.jumps = n[UC_VITA_COUNT_JUMPS];
        c.branches = n[UC_VITA_COUNT_BRANCHES];
        c.isb = n[UC_VITA_COUNT_ISB];
        c.dsb = n[UC_VITA_COUNT_DSB];
        c.dmb = n[UC_VITA_COUNT_DMB];
        return c;
    }

    // An access to the performance monitor.
    static std::uint32_t on_monitor(uc_engine*, std::uint32_t which, int write, std::uint32_t value, void* user) {
        // Outside a run too, when the host reads a register: then of the core it asks.
        Shared& shared = *static_cast<Shared*>(user);
        Impl& s = *const_cast<Impl*>(shared.selected);
        if (s.dead && s.running)
            return 0;
        try {
            if (!write)
                return s.monitor.read(which, s.counts());
            s.monitor.write(which, value, s.counts());
            // Kept on from the first time it is wanted: a change costs all the translated code, and
            // the kernel stops and starts the counters with every change of thread.
            if (!s.to_count && s.monitor.needs_code()) {
                s.count_code(true);
                uc_emu_stop(s.get());
            }
        } catch (const ArmMonitor::Refused& e) {
            if (s.running) {  // told when Unicorn has returned, with the program counter on it
                s.refused = "core " + std::to_string(s.index) + ": " + (write ? "write" : "read") + " of p15, 0, c9, c" +
                            std::to_string(which >> 4) + ", " + std::to_string(which & 0xF) + ": " + e.what();
                s.cut();
            }
        } catch (...) {
            s.thrown = std::current_exception();
            s.cut();
        }
        return 0;
    }

    // Everything between the RAM ranges becomes a region whose accesses call back here.
    void map_gaps() {
        std::deque<Gap>& gaps = shared->gaps;
        std::uint64_t at = 0;
        const auto gap = [&](std::uint64_t end) {
            if (end > at) {
                gaps.push_back(Gap{shared.get(), static_cast<Addr>(at)});
                must(uc_mmio_map(get(), at, end - at, &on_read, &gaps.back(), &on_write, &gaps.back()), "map bus range");
            }
        };
        for (const RamRange& r : shared->ram) {
            gap(r.base);
            at = r.base + r.size;
        }
        gap(kSpaceEnd);
        shared->gaps_mapped = true;
    }

    std::uint32_t read_reg(int id) const {
        std::uint32_t value = 0;
        must(uc_reg_read(get(), id, &value), "read register");
        return value;
    }
    void write_reg(int id, std::uint32_t value) { must(uc_reg_write(get(), id, &value), "write register"); }

    std::uint32_t sysreg(unsigned cp, unsigned opc1, unsigned crn, unsigned crm, unsigned opc2, bool secure_bank) const {
        std::uint32_t value = 0;
        const auto arg = [](unsigned n) { return n > 15 ? -1 : static_cast<int>(n); };
        const uc_err err = uc_vita_sysreg_read(get(), arg(cp), arg(opc1), arg(crn), arg(crm), arg(opc2), secure_bank ? 1 : 0, &value);
        if (err == UC_ERR_ARG)
            throw std::logic_error("ArmCore::sysreg: no register to read at p" + std::to_string(cp) + ", " +
                                   std::to_string(opc1) + ", c" + std::to_string(crn) + ", c" + std::to_string(crm) + ", " +
                                   std::to_string(opc2));
        must(err, "read system register");
        return value;
    }
    bool secure() const {
        return (sysreg(15, 0, 1, 1, 0, true) & 1) == 0 || (read_reg(UC_ARM_REG_CPSR) & kCpsrMode) == kModeMonitor;
    }

    // Where the run is: how many instructions have begun, with the one that is making an
    // access or taking an exception, and where that one is.
    struct Progress {
        std::uint64_t started;
        std::uint32_t pc;
    };
    Progress progress() const {
        std::uint64_t left = 0;
        std::uint32_t pc = 0;
        must(uc_vita_progress(get(), &left, &pc), "progress");
        return {budget - left, pc};
    }

    // Tells on_trace, with the core's number in front. It is called from inside a run,
    // under Unicorn's frames, so what the receiver throws is held until Unicorn returns.
    // `what` makes the text, which is only asked for if there is somebody to hear it.
    template <typename Text>
    void say(const Text& what) {
        if (!owner->on_trace || dead)
            return;
        try {
            owner->on_trace("core " + std::to_string(index) + ": " + what());
        } catch (...) {
            thrown = std::current_exception();
            if (running)
                die();
            else
                std::rethrow_exception(*thrown);
        }
    }

    // Unicorn calls this when the core takes an exception to the guest's vectors, and
    // when it has changed world.
    static void on_cpu_event(uc_engine*, uc_vita_trace_kind kind, std::uint32_t a, std::uint32_t b, std::uint32_t c, void* user) {
        const Back back(user);
        Impl& s = back.core();
        if (kind == UC_VITA_TRACE_UNMODELLED) {
            // A register the model would take only through a catch-all definition. The
            // access has not been done; the run ends on this instruction, as it does
            // for a device offset nobody modelled.
            if (s.dead)
                return;
            try {
                s.diag.stop("unmodelled system register", c,
                            "core " + std::to_string(s.index) + ": " + (b ? "read" : "write") + " of p" +
                                std::to_string((a >> 16) & 0xF) + ", " + std::to_string((a >> 12) & 0xF) + ", c" +
                                (a >> 20 ? std::to_string((a >> 4) & 0xF) + " (64 bits)"
                                         : std::to_string((a >> 8) & 0xF) + ", c" + std::to_string((a >> 4) & 0xF) + ", " + std::to_string(a & 0xF)));
            } catch (...) {
                s.thrown = std::current_exception();
            }
            s.cut();
            return;
        }
        if (kind == UC_VITA_TRACE_CODE || kind == UC_VITA_TRACE_TRANSLATIONS) {
            if (s.dead)
                return;
            Operation op;
            if (kind == UC_VITA_TRACE_CODE) {
                op.here = true;
                op.shared = c != 0;
                if (a)
                    op.what.line = b;
            } else {
                op.what.what = ArmMaintenance::What::Translations;
                op.shared = true;
            }
            s.operations.push_back(op);
            uc_emu_stop(s.get());
            return;
        }
        if (kind == UC_VITA_TRACE_SEV) {
            if (s.dead)
                return;
            s.sent_event = true;
            if (s.owner->on_sev) {
                try {
                    s.owner->on_sev();
                } catch (...) {
                    s.thrown = std::current_exception();
                    s.die();
                }
            }
            if (s.sent_event)
                uc_emu_stop(s.get());
            return;
        }
        if (kind == UC_VITA_TRACE_WORLD) {
            s.say([&] { return std::string(a ? "secure" : "non-secure") + " world, from " + hex8(b); });
            return;
        }
        if (s.dead)
            return;
        s.taken++;
        if (a == 5 || a == 6)
            s.interrupts++;
        // b is the instruction that caused it, or, for an interrupt and a failed fetch,
        // the one that did not run.
        const auto what = [a, b, c]() -> std::string {
            switch (a) {
            case 1: return "undefined instruction at " + hex8(b);
            case 2: return "svc at " + hex8(b);
            case 3: return "prefetch abort at " + hex8(b) + ", address " + hex8(c);
            case 4: return "data abort at " + hex8(b) + ", address " + hex8(c);
            case 5: return "IRQ at " + hex8(b);
            case 6: return "FIQ at " + hex8(b);
            case 7: return "bkpt at " + hex8(b);
            case 13: return "smc at " + hex8(b);
            default: return "number " + std::to_string(a) + " at " + hex8(b);
            }
        };
        s.say([&] { return "exception: " + what(); });
        if (const std::uint64_t started = s.progress().started; started != s.exceptions_at) {
            s.exceptions_at = started;
            s.exceptions = 0;
        }
        if (++s.exceptions >= kExceptionLoop && !s.dead) {
            // Nothing is counted while this goes on, so the instruction limit cannot end it.
            try {
                s.diag.stop("exception loop", b,
                            "core " + std::to_string(s.index) + ": " + std::to_string(s.exceptions) +
                                " exceptions with no instruction run between them; the last was a " + what());
            } catch (...) {
                s.thrown = std::current_exception();
            }
            s.die();
        }
    }

    void drop(const ArmMaintenance& m) {
        if (m.what == ArmMaintenance::What::Translations) {
            must(uc_vita_drop(get(), UC_VITA_DROP_TRANSLATIONS, 0), "drop translations");
        } else if (!m.line) {
            // The guest does this hundreds of times a second and hardly any code has
            // changed: what is still translated from the same bytes may stay.
            must(uc_vita_drop(get(), UC_VITA_DROP_CHANGED, 0), "drop changed code");
        } else {
            // The same memory may be mapped at several addresses, and Unicorn keeps
            // the code it translated from each of them apart.
            const Addr at = *m.line & kLineMask;
            const std::uint8_t* host = nullptr;
            for (const RamRange& r : shared->ram)
                if (at >= r.base && at - r.base < r.size)
                    host = r.host + (at - r.base);
            for (const RamRange& r : shared->ram)
                if (host && host >= r.host && host < r.host + r.size)
                    must(uc_vita_drop(get(), UC_VITA_DROP_LINE, r.base + static_cast<Addr>(host - r.host)), "drop line");
        }
    }

    // Between two instructions, with Unicorn not running.
    void do_operations() {
        const std::vector<Operation> now = std::move(operations);
        operations.clear();
        for (const Operation& op : now)
            if (op.here)
                drop(op.what);
        for (const Operation& op : now)
            if (op.shared && owner->on_shared_maintenance && !thrown) {
                try {
                    owner->on_shared_maintenance(op.what);
                } catch (...) {
                    thrown = std::current_exception();
                }
            }
    }

    // A stop asked for from inside a run holds before the next instruction.
    void die() {
        dead = true;
        uc_emu_stop(get());
    }
    // A stop because of something the instruction in progress did (a device access, a
    // register): it is given up, does not count, and the program counter stays on it.
    void cut() {
        dead = true;
        uc_vita_abandon(get());
    }

    void fault(const BusFault& f, std::uint32_t at) {
        const char* what = f.access == Access::Read ? "read" : f.access == Access::Write ? "write" : "fetch";
        diag.stop("bus fault", at,
                  "core " + std::to_string(index) + ": " + what + " of " + std::to_string(f.size) + " bytes at " +
                      hex8(f.addr) + " (" + bus.region_name(f.addr) + ")");
    }

    // Before a device access: the instructions completed so far are counted, so the
    // access is seen in its place, and the bus and the report learn where the core is.
    std::uint32_t before_access() {
        const Progress at = progress();
        const std::uint64_t completed = at.started ? at.started - 1 : 0;  // all but the one making the access
        if (completed > reported) {
            diag.note_instructions(completed - reported);
            reported = completed;
        }
        bus.set_pc(at.pc);
        diag.set_pc(at.pc);
        return at.pc;
    }

    // The core stands still until a device has answered. Unicorn is told to stop, to go on with a
    // run that is shorter by that: what is due on the machine's clock must come after the same
    // instruction however long the runs are.
    void wait() {
        waited += std::uint64_t{read_cost} * cost;
        waited_now += read_cost;
        waits = true;
        uc_emu_stop(get());
    }

    std::uint32_t bus_read(Addr addr, unsigned size) {
        std::uint32_t value = 0;
        if (dead)
            return value;
        try {
            const std::uint32_t at = before_access();
            BusFault f;
            if (!diag.stopped() && !bus.read(addr, size, value, &f))
                fault(f, at);
            if (read_cost && addr >> 24 != kPrivate)
                wait();
            if (diag.stopped())  // the fault, a device that stops the run itself, or a stuck wait
                cut();
        } catch (...) {
            thrown = std::current_exception();
            cut();
        }
        return value;
    }

    void bus_write(Addr addr, unsigned size, std::uint32_t value) {
        if (dead)
            return;
        try {
            const std::uint32_t at = before_access();
            BusFault f;
            if (!diag.stopped() && !bus.write(addr, size, value, &f))
                fault(f, at);
            if (diag.stopped())  // the fault, a device that stops the run itself, or a stuck wait
                cut();
        } catch (...) {
            thrown = std::current_exception();
            cut();
        }
    }

    // These three are called from Unicorn's C and generated code: no exception may
    // leave them.
    static std::uint64_t on_read(uc_engine*, std::uint64_t offset, unsigned size, void* user) {
        const Gap& g = *static_cast<const Gap*>(user);
        const Back back(g.shared);
        return back.core().bus_read(g.base + static_cast<Addr>(offset), size);
    }
    static void on_write(uc_engine*, std::uint64_t offset, unsigned size, std::uint64_t value, void* user) {
        const Gap& g = *static_cast<const Gap*>(user);
        const Back back(g.shared);
        back.core().bus_write(g.base + static_cast<Addr>(offset), size, static_cast<std::uint32_t>(value));
    }
    // Code is fetched only from RAM given to map_ram: anywhere else is a stop, at the
    // address the core tried to execute. The instruction there never began.
    static bool on_bad_fetch(uc_engine*, uc_mem_type, std::uint64_t address, int size, std::int64_t, void* user) {
        const Back back(user);
        Impl& s = back.core();
        if (!s.dead) {
            try {
                s.bad_fetch = true;
                s.fetch_pc = static_cast<Addr>(address);
                s.die();
                s.fault(BusFault{s.fetch_pc, static_cast<unsigned>(size), Access::Execute}, s.fetch_pc);
            } catch (...) {
                s.thrown = std::current_exception();
            }
        }
        return false;
    }

    // Whether that line ends the sleep: a wfi's whatever the core masks.
    bool wakes(unsigned n) const { return line[n] && !(asleep == Asleep::Event && read_reg(UC_ARM_REG_CPSR) & (n ? kCpsrFiq : kCpsrIrq)); }
    bool stays_asleep() const { return asleep != Asleep::No && !(asleep == Asleep::Event && event) && !wakes(0) && !wakes(1); }

    // `count` of them, and then as far as the next branch, but not more than `max_instructions`.
    RunResult run(std::uint64_t count, std::uint64_t max_instructions) {
        if (diag.stopped())
            return RunResult{0, StopReason::Fault};
        if (max_instructions == 0)
            return RunResult{0, StopReason::Budget};
        if (asleep != Asleep::No) {
            if (stays_asleep())
                return RunResult{0, StopReason::Sleep};
            const bool fiq = wakes(1), by_event = asleep == Asleep::Event && event;
            asleep = Asleep::No;
            if (by_event)
                event = false;  // what the wfe was waiting for
            say([&] { return by_event ? std::string("wake: event") : "wake: " + std::string(fiq ? "FIQ" : "IRQ") + " line high"; });
        }
        if (event) {
            event = false;
            must(uc_vita_set_event(get(), 1), "event");
        }
        if (!shared->gaps_mapped)
            map_gaps();
        shared->has_run = true;
        // It has nothing translated when it starts: what the others have it may have as well, but
        // only what is still translated from what the memory holds.
        if (std::exchange(cold, false)) {
            drop({ArmMaintenance::What::Code, {}});
            if (!shared->to_count)
                set_counting(false);
        }
        if (fresh) {
            must(uc_vita_drop(get(), UC_VITA_DROP_CODE, 0), "drop code");
            drop({ArmMaintenance::What::Translations, {}});
        }

        budget = max_instructions;
        waited_now = 0;
        reported = 0;
        waits = dead = bad_fetch = sent_event = ended = false;
        exceptions = 0;
        thrown.reset();

        uc_err err = UC_ERR_OK;
        int halted = 0;
        std::uint64_t done = 0;
        for (;;) {
            running = true;
            shared->runs = this;
            const std::uint64_t gone = done + waited_now;
            std::uint64_t left = max_instructions - gone;
            budget = done + left;
            err = uc_vita_run(get(), count > gone ? count - gone : 0, left, &left);
            running = false;
            done = budget - left;
            must(uc_vita_halted(get(), &halted), "halted");
            if (bad_fetch)  // the program counter is left on what could not be fetched
                write_reg(UC_ARM_REG_PC, fetch_pc | ((read_reg(UC_ARM_REG_CPSR) & kCpsrThumb) ? 1u : 0u));
            const bool maintained = !operations.empty() || (to_count && !shared->counting);
            do_operations();
            if (to_count)
                set_counting(true);
            // A stop that was only for something the guest invalidated, or for a device: go on.
            const bool waited_here = std::exchange(waits, false);
            if ((maintained || waited_here) && done + waited_now < (waited_now ? count : max_instructions) && !sent_event && !ended && !dead && !halted && !thrown && err == UC_ERR_OK && !diag.stopped())
                continue;
            break;
        }
        instructions += done;
        if (done > reported)
            diag.note_instructions(done - reported);
        if (thrown)
            std::rethrow_exception(*thrown);
        if (!refused.empty())
            diag.stop("unmodelled system register", read_reg(UC_ARM_REG_PC), std::exchange(refused, {}));
        if (err != UC_ERR_OK && !diag.stopped())
            diag.stop("cpu error", read_reg(UC_ARM_REG_PC),
                      "core " + std::to_string(index) + ": the translator gave up: " + uc_strerror(err));

        if (diag.stopped())
            return RunResult{done, StopReason::Fault};
        if (halted) {
            // The core ran wfi or wfe (perhaps as the last instruction of the count).
            // Unicorn forgets the halt when it is started again, so it is remembered here.
            asleep = halted == 2 ? Asleep::Event : Asleep::Interrupt;
            say([&] { return std::string("sleep: ") + (halted == 2 ? "wfe" : "wfi") + " at " + hex8(progress().pc); });
            return RunResult{done, StopReason::Sleep};
        }
        if (sent_event || ended || done + waited_now >= count)
            return RunResult{done, StopReason::Budget};
        // Unicorn has no other reason to return. If it finds one, that is not a sleep.
        diag.stop("cpu error", read_reg(UC_ARM_REG_PC),
                  "core " + std::to_string(index) + ": the translator stopped with nothing asking it to");
        return RunResult{done, StopReason::Fault};
    }
};

ArmCore::ArmCore(unsigned index, Bus& bus, Diagnostics& diag, ArmCore* with, std::uint32_t code_memory)
    : impl_(std::make_unique<Impl>(this, index, bus, diag, with ? with->impl_.get() : nullptr, code_memory)) {}
ArmCore::~ArmCore() = default;

void ArmCore::map_ram(Addr base, std::uint8_t* host, std::size_t size) {
    Impl::Shared& s = *impl_->shared;
    if (s.has_run)
        throw std::logic_error("ArmCore::map_ram after the core has run");
    if (!host || size == 0 || base % kPage || size % kPage || std::uint64_t{base} + size > kSpaceEnd)
        throw std::logic_error("ArmCore::map_ram: not whole pages inside the address space");
    // Cores that share their code have the same memory, and each is told of all of it.
    if (impl_->nth) {
        for (const Impl::RamRange& r : s.ram)
            if (r.base == base && r.host == host && r.size == size)
                return;
        throw std::logic_error("ArmCore::map_ram: not what the core has that it shares its code with");
    }
    auto it = s.ram.begin();
    while (it != s.ram.end() && it->base < base)
        ++it;
    if ((it != s.ram.end() && std::uint64_t{base} + size > it->base) ||
        (it != s.ram.begin() && (it - 1)->base + (it - 1)->size > base))
        throw std::logic_error("ArmCore::map_ram: overlaps RAM already given");
    must(uc_mem_map_ptr(s.uc, base, size, UC_PROT_ALL, host), "map RAM");
    s.ram.insert(it, Impl::RamRange{base, host, size});
}

RunResult ArmCore::run(std::uint64_t max_instructions) { return impl_->run(max_instructions, max_instructions); }
RunResult ArmCore::run_to_branch(std::uint64_t count, std::uint64_t most) { return impl_->run(std::min(count, most), most); }

void ArmCore::set_irq(unsigned line, bool level) {
    if (line > 1)
        throw std::logic_error("ArmCore::set_irq: line is 0 (IRQ) or 1 (FIQ)");
    impl_->line[line] = level;
    must(uc_vita_set_line(impl_->get(), static_cast<int>(line), level ? 1 : 0), "interrupt line");
}

// The RAM, the lines' levels and the count stay.
void ArmCore::reset() {
    if (impl_->running)
        throw std::logic_error("ArmCore::reset from inside its own run");
    impl_->reset();
}

std::uint32_t ArmCore::pc() const { return impl_->read_reg(UC_ARM_REG_PC); }
std::uint32_t ArmCore::reg(unsigned n) const { return impl_->read_reg(reg_id(n)); }
void ArmCore::set_reg(unsigned n, std::uint32_t value) { impl_->write_reg(reg_id(n), value); }
std::uint32_t ArmCore::cpsr() const { return impl_->read_reg(UC_ARM_REG_CPSR); }
// Inside a run the instruction that is asking (through a device or on_trace) has not
// completed: it is the last one begun.
std::uint64_t ArmCore::instructions() const {
    const Impl& s = *impl_;
    const std::uint64_t started = s.running ? s.progress().started : 0;
    return s.instructions + (started ? started - 1 : 0);
}
std::uint64_t ArmCore::clocks() const {
    const Impl& s = *impl_;
    return s.settled + (instructions() - s.settled_at) * s.cost + s.waited;
}
void ArmCore::set_cost(unsigned clocks_each, unsigned device_read) {
    Impl& s = *impl_;
    s.settled = clocks() - s.waited;
    s.settled_at = instructions();
    s.cost = clocks_each;
    s.read_cost = device_read;
}
void ArmCore::apply(const ArmMaintenance& maintenance) {
    const Impl* const runs = impl_->shared->runs;
    if (impl_->running || (runs && runs->running && maintenance.what == ArmMaintenance::What::Code))
        throw std::logic_error("ArmCore::apply from inside a run of the core, or of one it shares its code with");
    impl_->drop(maintenance);
}
void ArmCore::set_fresh(bool on) { impl_->fresh = on; }
bool ArmCore::signal_event() {
    impl_->event = true;
    return impl_->asleep == Impl::Asleep::Event;
}
bool ArmCore::awaits_event() const { return impl_->asleep == Impl::Asleep::Event; }
void ArmCore::sev_ends_nothing() { impl_->sent_event = false; }
void ArmCore::end_run() {
    if (!impl_->running)
        throw std::logic_error("ArmCore::end_run outside a run");
    impl_->ended = true;
    must(uc_emu_stop(impl_->get()), "stop");
}
bool ArmCore::stays_asleep() const {
    return impl_->stays_asleep();
}
bool ArmCore::halted() const { return impl_->asleep != Impl::Asleep::No; }
bool ArmCore::secure() const { return impl_->secure(); }
std::uint32_t ArmCore::sysreg(unsigned cp, unsigned opc1, unsigned crn, unsigned crm, unsigned opc2, bool secure_bank) const {
    return impl_->sysreg(cp, opc1, crn, crm, opc2, secure_bank);
}
unsigned ArmCore::index() const { return impl_->index; }

}  // namespace vitaemu
