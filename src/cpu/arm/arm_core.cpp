#include "cpu/arm/arm_core.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <deque>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#ifdef _MSC_VER
// Unicorn's platform.h defines a static usleep this file does not call. The warning
// is given at the end of the file, so it cannot be scoped to the include.
#pragma warning(disable : 4505)
#endif
#include <unicorn/unicorn.h>

#include "common/numbers.h"
#include "common/workers.h"
#include "cpu/arm/arm_caches.h"
#include "cpu/arm/arm_cost.h"
#include "cpu/arm/arm_monitor.h"
#include "cpu/arm/arm_preload.h"
#include "cpu/arm/arm_step.h"
#include "cpu/arm/arm_waits.h"

namespace vitaemu {

namespace {

constexpr std::uint64_t kPage = 0x1000, kSpaceEnd = 0x1'0000'0000ull;
constexpr Addr kPrivate = 0x1A;  // the top byte of the processor's private devices
constexpr std::uint32_t kCpsrThumb = 0x20, kCpsrFiq = 0x40, kCpsrIrq = 0x80, kCpsrMode = 0x1F, kModeMonitor = 0x16;
// Exceptions taken one after another with no instruction run between them. A few can
// be real (an abort, then an interrupt at its vector); a guest whose vector cannot be
// fetched through its own page tables takes them for ever.
constexpr unsigned kExceptionLoop = 16;
constexpr std::uint64_t kLongestRun = 1ull << 56;  // clocks
// ArmHint, in the 10 bits that Unicorn hands on from the cost of an instruction to its accesses
constexpr unsigned kSlackMask = 0x1FF, kSlackUnit = 4, kBlocks = 0x200;
constexpr std::uint32_t kLineMask = ~31u;  // an instruction cache line is 32 bytes

// A failure of Unicorn's own API: a bug here, not something the guest did.
void must(uc_err err, const char* what) {
    if (err != UC_ERR_OK)
        throw std::runtime_error(std::string("unicorn: ") + what + ": " + uc_strerror(err));
}

int reg_id(unsigned n) {
    if (n > 15)
        throw std::logic_error("ARM register number above 15");
    switch (n) {
    case 13: return UC_ARM_REG_SP;
    case 14: return UC_ARM_REG_LR;
    case 15: return UC_ARM_REG_PC;
    default: return UC_ARM_REG_R0 + static_cast<int>(n);
    }
}

ArmCode written_as(uc_vita_code code) {
    switch (code) {
    case UC_VITA_CODE_ARM: return ArmCode::Arm;
    case UC_VITA_CODE_THUMB_16: return ArmCode::Thumb16;
    default: return ArmCode::Thumb32;
    }
}

// What a program did wrong, of the exceptions that Unicorn tells of
std::optional<ArmCore::Fault::Why> why_of(std::uint32_t exception) {
    switch (exception) {
    case 1: return ArmCore::Fault::Why::Undefined;
    case 3: return ArmCore::Fault::Why::Fetch;
    case 4: return ArmCore::Fault::Why::Data;
    case 7: return ArmCore::Fault::Why::Bkpt;
    default: return std::nullopt;
    }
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
        std::vector<Impl*> all;          // of them those that there still are
        const Impl* selected = nullptr;  // whom Unicorn's functions are about
        Impl* runs = nullptr;
        std::vector<RamRange> ram;  // sorted by base
        std::deque<Gap> gaps;       // Unicorn holds pointers to these
        bool gaps_mapped = false;
        bool has_run = false;
        unsigned to_count = 0;  // of the cores: for as many the translated code is to count what it does
        bool counting = false;  // and it does
        ArmCost cost = nullptr, cost_in_code = nullptr;  // set_cost, and what is translated has it
        ArmCaches* caches = nullptr;
        std::unique_ptr<Workers> comparers;         // see on_compare
        ArmWaits* waits = nullptr;                  // set_waits
        ArmWaits* learnt = nullptr;                 // what is translated goes by it,
        bool learns = false;                        // or tells it how often it runs
        bool watch = false, watch_in_code = false;  // set_watch
        Shared() = default;
        ~Shared() {
            if (uc)
                uc_close(uc);
        }
        Shared(const Shared&) = delete;
        Shared& operator=(const Shared&) = delete;
        Shared(Shared&&) = delete;
        Shared& operator=(Shared&&) = delete;
        Impl& asked() const { return **std::ranges::find(all, selected); }  // the selected one, to change
        // Null where the PC has no threads to give. For a callback: nothing may be thrown there.
        Workers* workers() noexcept {
            try {
                if (!comparers)
                    comparers = std::make_unique<Workers>(std::clamp(std::thread::hardware_concurrency() / 2, 1u, 4u));
            } catch (const std::exception&) {
                return nullptr;
            }
            return comparers.get();
        }
    };
    // Unicorn calls back in the middle of a run: whoever was asked about meanwhile, it goes on with
    // the core that runs.
    struct Back {
        Shared& shared;
        explicit Back(void* user) : shared(*static_cast<Shared*>(user)) {}
        ~Back() {
            try {
                shared.runs->get();
            } catch (...) {
                std::terminate();  // it cannot be left to Unicorn's frames
            }
        }
        Back(const Back&) = delete;
        Back& operator=(const Back&) = delete;
        Back(Back&&) = delete;
        Back& operator=(Back&&) = delete;
        Impl& core() const { return *shared.runs; }
    };

    ArmGate* gate = nullptr;  // set_gate
    bool apart = false;
    struct Pass {
        ArmGate* const gate;
        const unsigned index;
        explicit Pass(const Impl& of, bool needed = true) : gate(needed ? of.gate : nullptr), index(of.index) {
            if (gate)
                gate->enter(index);
        }
        ~Pass() {
            if (gate)
                gate->leave(index);
        }
        Pass(const Pass&) = delete;
        Pass& operator=(const Pass&) = delete;
        Pass(Pass&&) = delete;
        Pass& operator=(Pass&&) = delete;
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
    bool fresh = false;  // set_fresh
    bool one = false;    // step
    // Maintenance the guest did in the run in progress, dealt with once Unicorn has
    // returned: translated code cannot be dropped while it is running.
    struct Operation {
        ArmMaintenance what;
        bool here = false, shared = false;  // to be dropped on this core; to be told to the others
    };
    std::vector<Operation> operations;
    ArmMonitor monitor;
    ArmPreload preload;
    std::string refused;                      // what the guest asked of it that it does not do
    std::uint64_t taken = 0, interrupts = 0;  // exceptions, and those of them that are IRQ or FIQ
    bool to_count = false;                    // the translated code is to count what it does
    bool cold = true;                         // has not run since its reset
    std::uint64_t instructions = 0;
    std::uint64_t spent = 0;      // in parts of a clock
    unsigned read_cost = 0;       // in clocks
    ArmCaches* caches = nullptr;  // that Unicorn has been told about
    uc_vita_memory_t memory{};

    // The run in progress, or the last one. Unicorn counts the instructions, and what they take.
    std::uint64_t budget = 0;      // in parts of a clock
    std::uint64_t waited_now = 0;  // for devices, in parts of a clock
    std::uint64_t begun = 0;       // instructions, but for those since Unicorn was started last
    bool waits = false;
    bool reached_bus = false;         // an access of it went there
    std::uint64_t reported = 0;       // how many Diagnostics has been told about
    unsigned exceptions = 0;          // exceptions taken in a row, with no instruction between them,
    std::uint64_t exceptions_at = 0;  // ... when so many instructions had begun
    bool ended = false;               // a device asked for the run to end (end_run)
    bool sent_event = false;          // the guest ran sev: a stop was requested, for the host to pass it on
    bool dead = false;                // the run cannot go on: nothing more reaches the bus
    bool bad_fetch = false;           // the core tried to execute at fetch_pc, which is not RAM
    std::uint32_t fetch_pc = 0;
    // An exception from a device, held until Unicorn has returned. Optional, because to clear
    // and to look at an exception_ptr are calls into the C++ library, and every run does both.
    std::optional<std::exception_ptr> thrown;

    Impl(ArmCore* core, unsigned number, Bus& on, Diagnostics& diagnostics, Impl* with, std::uint32_t code_memory)
        : owner(core), index(number), bus(on), diag(diagnostics) {
        preload.ask = [this](std::uint32_t asked, std::uint64_t at) {
            if (caches)
                caches->preload(index, asked, at);
        };
        preload.set_pace(kParts, 0);
        if (with) {
            if (with->shared->has_run)
                throw std::logic_error("ArmCore: a core that shares its code with one that has run");
            shared = with->shared;
            must(uc_vita_add_core(shared->uc, static_cast<int>(index)), "one more core");
            nth = shared->cores++;
            shared->all.push_back(this);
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
        must(uc_vita_set_cost(uc, &on_cost, shared.get()), "costs");
        must(uc_vita_set_trace(uc, &on_cpu_event, shared.get()), "trace");
        must(uc_vita_set_monitor(uc, &on_monitor, shared.get()), "performance monitor");
        must(uc_vita_set_compare(uc, &on_compare, shared.get()), "comparison of code");
        must(uc_vita_set_preload(uc, &on_preload, shared.get()), "preload engine");
        uc_hook hook = 0;
        must(uc_hook_add(uc, &hook, UC_HOOK_MEM_FETCH_PROT | UC_HOOK_MEM_FETCH_UNMAPPED,
                         reinterpret_cast<void*>(&on_bad_fetch), shared.get(), 1, 0),
             "fetch hook");
        shared->cores = 1;
        shared->all.push_back(this);
    }
    ~Impl() {
        if (!shared)
            return;
        std::erase(shared->all, this);
        count_code(false);
        if (caches)  // Unicorn has a pointer to `memory`, and lives on with the other cores
            uc_vita_set_memory(get(), nullptr);
        if (shared->selected == this)
            shared->selected = nullptr;
        if (shared->runs == this)
            shared->runs = nullptr;
    }
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;
    Impl(Impl&&) = delete;
    Impl& operator=(Impl&&) = delete;

    void count_code(bool on) {
        if (on != to_count)
            shared->to_count += on ? 1 : -1;
        to_count = on;
    }

    void set_counting(bool on) const {
        if (on != shared->counting)
            must(uc_vita_count_code(get(), on), "count");
        shared->counting = on;
    }

    // A cold reset.
    void reset() {
        must(uc_vita_reset_core(get()), "reset");
        if (shared->caches)
            shared->caches->reset(index);
        cold = true;
        for (int n = 0; n < 2; n++) {
            if (line[n])
                must(uc_vita_set_line(get(), n, 1), "interrupt line");
        }
        asleep = Asleep::No;
        event = false;
        monitor.reset();
        preload.reset();
        preload.set_pace(kParts, 0);
        count_code(false);
    }

    ArmCounts counts() const {
        std::uint64_t n[UC_VITA_COUNTS] = {};
        must(uc_vita_counts(get(), n), "counts");
        ArmCounts c;
        c.clocks = owner->clocks();
        c.exceptions = taken;
        c.interrupts = interrupts;
        c.returns = n[UC_VITA_COUNT_RETURNS];
        c.contexts = n[UC_VITA_COUNT_CONTEXTS];
        c.loads = n[UC_VITA_COUNT_LOADS];
        c.stores = n[UC_VITA_COUNT_STORES];
        c.doublewords = n[UC_VITA_COUNT_DOUBLEWORDS];
        c.misaligned = n[UC_VITA_COUNT_MISALIGNED];
        c.immediate_branches = n[UC_VITA_COUNT_IMMEDIATE_BRANCHES];
        c.jumps = n[UC_VITA_COUNT_JUMPS];
        c.function_returns = n[UC_VITA_COUNT_FUNCTION_RETURNS];
        c.isb = n[UC_VITA_COUNT_ISB];
        c.dsb = n[UC_VITA_COUNT_DSB];
        c.dmb = n[UC_VITA_COUNT_DMB];
        c.exclusive_failed = n[UC_VITA_COUNT_EXCLUSIVE_FAILED];
        c.exclusive_done = n[UC_VITA_COUNT_EXCLUSIVE_STORES] - c.exclusive_failed;
        ArmGroups groups;
        static_assert(UC_VITA_COUNT_KINDS + groups.size() == UC_VITA_COUNTS &&
                      static_cast<int>(ArmGroup::Return) == UC_VITA_COST_KIND_RETURNS);
        std::copy_n(n + UC_VITA_COUNT_KINDS, groups.size(), groups.begin());
        c.of = arm_group_counts(groups);
        if (caches) {
            const ArmCaches::Counts& m = caches->counts(index);
            c.code_misses = m.code_misses;
            c.data_misses = m.data_misses;
            c.evictions = m.evictions;
            c.mispredicted = m.mispredicted;
            c.near_code_misses = m.near_code_misses;
            c.near_data_misses = m.near_data_misses;
            c.table_walks = m.table_walks;
            c.asked_others = m.asked_others;
            c.others_had = m.others_had;
            c.code_waits = m.code_waits / kParts;
            c.load_waits = m.load_waits / kParts;
            c.store_waits = m.store_waits / kParts;
        }
        const ArmPreload::Counts& p = preload.counts();
        c.preload_asked = p.asked;
        c.preload_skipped = p.skipped;
        c.preload_flushed = p.flushed;
        c.preload_done = p.done;
        c.preload_refused = p.refused;
        c.preload_programmed = p.programmed;
        return c;
    }

    // Of the core's own time, in parts of a clock.
    std::uint64_t now() const { return spent + (running ? progress().took + waited_now : 0); }

    // The preload engine's registers and operations, and what else it has to know.
    static std::uint32_t on_preload(uc_vita_preload what, std::uint32_t first, std::uint32_t second, std::uint32_t asid,
                                    void* user) {
        Shared& shared = *static_cast<Shared*>(user);
        Impl& s = shared.asked();
        if (s.dead && s.running)
            return 0;
        ArmPreload& p = s.preload;
        try {
            const std::uint64_t at = s.now();
            p.settle(at);
            switch (what) {
            case UC_VITA_PRELOAD_STATUS: return p.running();
            case UC_VITA_PRELOAD_PLACES: return p.places();
            case UC_VITA_PRELOAD_FLUSH: p.flush(at); break;
            case UC_VITA_PRELOAD_PAUSE: p.pause(at); break;
            case UC_VITA_PRELOAD_RESUME: p.resume(at); break;
            case UC_VITA_PRELOAD_KILL: p.kill(at); break;
            case UC_VITA_PRELOAD_PACE: p.set_pace((std::uint64_t{first} + 1) * kParts, at); break;
            case UC_VITA_PRELOAD_NEW: {
                const auto page = [&](std::uint32_t address) -> std::optional<Addr> {
                    std::uint32_t base = 0;
                    if (uc_vita_physical(shared.uc, address, &base) != UC_ERR_OK ||
                        std::ranges::none_of(
                            shared.ram, [&](const RamRange& r) { return base >= r.base && base - r.base < r.size; }))
                        return std::nullopt;
                    return base;
                };
                p.program(ArmPreload::lines(first, second, page), asid, at);
                break;
            }
            case UC_VITA_PRELOAD_FORGET: {
                const std::optional<std::uint32_t> space = first > 0xFF ? std::nullopt : std::optional(first);
                bool left = false;
                for (Impl* const other : shared.all) {
                    if (other == &s || second)
                        other->preload.forget(space, other == &s ? at : other->spent);
                    left |= other->preload.has();
                }
                return left;
            }
            }
        } catch (...) {
            s.thrown = std::current_exception();
            s.cut();
        }
        return 0;
    }

    // An access to the performance monitor.
    static std::uint32_t on_monitor(uc_engine* /*unused*/, std::uint32_t which, int write, std::uint32_t value,
                                    void* user) {
        // Outside a run too, when the host reads a register: then of the core it asks.
        Shared& shared = *static_cast<Shared*>(user);
        Impl& s = shared.asked();
        if (s.dead && s.running)
            return 0;
        try {
            if (s.preload.works())
                s.preload.settle(s.now());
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
                s.refused = "core " + std::to_string(s.index) + ": " + (write ? "write" : "read") +
                            " of p15, 0, c9, c" + std::to_string(which >> 4) + ", " + std::to_string(which & 0xF) +
                            ": " + e.what();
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
                must(uc_mmio_map(get(), at, end - at, &on_read, &gaps.back(), &on_write, &gaps.back()),
                     "map bus range");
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
    void write_reg(int id, std::uint32_t value) const { must(uc_reg_write(get(), id, &value), "write register"); }

    std::uint32_t sysreg(unsigned cp, unsigned opc1, unsigned crn, unsigned crm, unsigned opc2,
                         bool secure_bank) const {
        std::uint32_t value = 0;
        const auto arg = [](unsigned n) { return n > 15 ? -1 : static_cast<int>(n); };
        const uc_err err =
            uc_vita_sysreg_read(get(), arg(cp), arg(opc1), arg(crn), arg(crm), arg(opc2), secure_bank ? 1 : 0, &value);
        if (err == UC_ERR_ARG) {
            throw std::logic_error("ArmCore::sysreg: no register to read at p" + std::to_string(cp) + ", " +
                                   std::to_string(opc1) + ", c" + std::to_string(crn) + ", c" + std::to_string(crm) +
                                   ", " + std::to_string(opc2));
        }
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
        std::uint64_t took;  // all but the one that is making an access, in parts of a clock
        std::uint32_t pc;
    };
    Progress progress() const {
        uc_vita_progress_t now{};
        must(uc_vita_progress(get(), &now), "progress");
        return {begun + now.ran, budget - static_cast<std::uint64_t>(now.left) - now.cost, now.pc};
    }

    // The caches are told what the core touches, and say how long it waits for that.
    static std::uint32_t on_touch(const uc_vita_touched_t* t, void* user) {
        Impl& s = *static_cast<Impl*>(user);
        if (t->what == UC_VITA_TOUCH_FORGET) {
            s.forget(*t);
            return 0;
        }
        const std::uint32_t at = t->physical;
        if (t->what < UC_VITA_TOUCH_WAY && std::none_of(
                                               s.shared->ram.begin(), s.shared->ram.end(),
                                               [&](const RamRange& r) { return at >= r.base && at - r.base < r.size; }))
            return 0;  // a device: bus_read
        ArmCaches::Touch touch;
        touch.address = t->address;
        touch.physical = at;
        touch.memory = t->memory;
        touch.space = t->space;
        touch.tag = t->tag;
        touch.what = static_cast<ArmCaches::Access>(t->what);
        touch.size = t->size;
        const bool way = t->what == UC_VITA_TOUCH_WAY;
        touch.slack = way ? t->hint : (t->hint & kSlackMask) * kSlackUnit;
        touch.blocks = !way && t->hint & kBlocks;
        touch.at = s.time(t->left);
        touch.pc = t->pc;
        if (s.preload.works())
            s.preload.settle(touch.at);
        const unsigned waited = s.caches->touch(s.index, touch);
        if (s.shared->learns && waited)
            s.learn(waited, false);
        return waited;
    }
    // The guest has address translations dropped, or branches, by this core or by all.
    void forget(const uc_vita_touched_t& t) const {
        ArmCaches::Translations which;
        if (t.hint & UC_VITA_FORGET_ADDRESS)
            which.page = t.address;
        if (t.hint & UC_VITA_FORGET_SPACE)
            which.space = t.space;
        for (unsigned n = 0; n < ArmCaches::kCores; n++) {
            if (n != index && !(t.hint & UC_VITA_FORGET_EVERYWHERE))
                continue;
            if (t.hint & UC_VITA_FORGET_BRANCHES) {
                caches->drop_branches(n);
            } else {
                caches->drop_translations(n, which);
            }
        }
    }
    static std::uint32_t on_branch(uc_vita_branch what, std::uint32_t from, std::uint32_t next, std::uint32_t to,
                                   void* user) {
        Impl& s = *static_cast<Impl*>(user);
        const unsigned waited = s.caches->branch(s.index, static_cast<ArmBranch>(what), from, next, to);
        if (s.shared->learns && waited)
            s.learn(waited, true);  // it is told as the next block begins
        return waited;
    }
    // The core has waited in the block that it is in, or in the one before it.
    void learn(unsigned waited, bool before) const {
        std::uint64_t* in = nullptr;
        std::uint64_t* last = nullptr;
        must(uc_vita_blocks(get(), &in, &last), "blocks");
        if (std::uint64_t* const runs = before ? last : in) {
            static_assert(std::is_standard_layout_v<ArmWaits::Block>);  // where its first member is, it is
            reinterpret_cast<ArmWaits::Block*>(runs)->waited += waited;
        }
    }
    static std::uint64_t* on_block(const uc_vita_instruction_t* /*first*/, void* user) {
        return &static_cast<const Shared*>(user)->learnt->begin().runs;
    }
    static ArmInstruction instruction(const uc_vita_instruction_t* it, const ArmWaits* waits) {
        return {it->instruction, written_as(it->code), it->address, it->privileged != 0, it->page, waits};
    }
    std::uint64_t time(std::int64_t left) const {
        return spent + waited_now + budget - static_cast<std::uint64_t>(left);
    }
    void have_caches() {
        static_assert(ArmCaches::kSeen == UC_VITA_SEEN &&
                      static_cast<int>(ArmCaches::Access::Barrier) == UC_VITA_TOUCH_BARRIER &&
                      static_cast<int>(ArmBranch::Indirect) == UC_VITA_BRANCH_INDIRECT &&
                      ArmCaches::kWalked == UC_VITA_MEMORY_WALKED);
        caches = shared->caches;
        if (caches) {
            memory = {{caches->seen(index, ArmCaches::Access::Load), caches->seen(index, ArmCaches::Access::Store),
                       caches->seen(index, ArmCaches::Access::Fetch)},
                      &on_touch,
                      &on_branch,
                      this,
                      caches->checked()};
        }
        must(uc_vita_set_memory(get(), caches ? &memory : nullptr), "caches");
    }

    static std::uint32_t on_cost(const uc_vita_instruction_t* it, void* user) {
        const Shared& shared = *static_cast<const Shared*>(user);
        const ArmInstruction at = instruction(it, shared.learns ? nullptr : shared.learnt);
        if (shared.learns)
            shared.learnt->add(at);
        const unsigned cost = shared.cost_in_code ? shared.cost_in_code(at) : kParts;
        return shared.counting ? cost | static_cast<std::uint32_t>(arm_group(at)) << UC_VITA_COST_KIND_SHIFT : cost;
    }

    static std::uint32_t on_way(const uc_vita_instruction_t* it, std::uint32_t* target, void* /*unused*/) {
        using K = ArmWay::Kind;
        static_assert(static_cast<int>(K::Branch) == UC_VITA_WAY_BRANCH &&
                      static_cast<int>(K::Indirect) == UC_VITA_WAY_INDIRECT &&
                      static_cast<int>(K::Barrier) == UC_VITA_WAY_BARRIER &&
                      static_cast<int>(K::Exception) == UC_VITA_WAY_EXCEPTION);
        const ArmWay way = arm_way(it->instruction, written_as(it->code), it->address);
        *target = way.to;
        return static_cast<std::uint32_t>(way.kind) | (way.link ? UC_VITA_WAY_LINK : 0) |
               (way.wide ? UC_VITA_WAY_WIDE : 0);
    }

    static int on_stop(uc_engine* /*unused*/, std::uint32_t pc, std::uint32_t address, int watched, void* user) {
        Impl& s = *static_cast<Shared*>(user)->runs;
        if (s.dead || !s.owner->on_stop)
            return 0;
        using Why = ArmStopped::Why;
        try {
            constexpr std::array kWhy{Why::Place, Why::Read, Why::Write};
            if (!s.owner->on_stop({kWhy.at(static_cast<std::size_t>(watched)), pc, address}))
                return 0;
            s.ended = true;
        } catch (...) {
            s.thrown = std::current_exception();
            s.dead = true;
        }
        return 1;
    }

    // Tells on_trace, with the core's number in front. It is called from inside a run,
    // under Unicorn's frames, so what the receiver throws is held until Unicorn returns.
    // `what` makes the text, which is only asked for if there is somebody to hear it.
    template <typename Text>
    void say(const Text& what) {
        if (!owner->on_trace || dead)
            return;
        const Pass pass(*this, apart);  // else whoever runs it has the lock
        try {
            owner->on_trace("core " + std::to_string(index) + ": " + what());
        } catch (...) {
            thrown = std::current_exception();
            if (running) {
                die();
            } else {
                std::rethrow_exception(*thrown);
            }
        }
    }

    // Unicorn calls this when the core takes an exception to the guest's vectors, and
    // when it has changed world.
    static void on_cpu_event(uc_engine* /*unused*/, uc_vita_trace_kind kind, std::uint32_t a, std::uint32_t b,
                             std::uint32_t c, void* user) {
        const Back back(user);
        Impl& s = back.core();
        const Pass pass(s);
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
                                         : std::to_string((a >> 8) & 0xF) + ", c" + std::to_string((a >> 4) & 0xF) +
                                               ", " + std::to_string(a & 0xF)));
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
                if (a)
                    op.what.line = b;
                op.shared = true;
            }
            s.operations.push_back(op);
            uc_emu_stop(s.get());
            return;
        }
        if (kind == UC_VITA_TRACE_FLOAT) {
            if (s.dead || !s.owner->on_float)
                return;
            try {
                s.owner->on_float(a);
            } catch (...) {
                s.thrown = std::current_exception();
                s.die();
            }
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
            s.say([&] { return std::string(a ? "secure" : "non-secure") + " world, from " + hex_digits(b); });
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
            case 1: return "undefined instruction at " + hex_digits(b);
            case 2: return "svc at " + hex_digits(b);
            case 3: return "prefetch abort at " + hex_digits(b) + ", address " + hex_digits(c);
            case 4: return "data abort at " + hex_digits(b) + ", address " + hex_digits(c);
            case 5: return "IRQ at " + hex_digits(b);
            case 6: return "FIQ at " + hex_digits(b);
            case 7: return "bkpt at " + hex_digits(b);
            case 13: return "smc at " + hex_digits(b);
            default: return "number " + std::to_string(a) + " at " + hex_digits(b);
            }
        };
        s.say([&] { return "exception: " + what(); });
        if (const auto why = why_of(a); why && s.owner->on_fault && !s.dead) {
            try {
                const bool reached_out = why == Fault::Why::Fetch || why == Fault::Why::Data;
                s.owner->on_fault({*why, b, reached_out ? c : 0});
            } catch (...) {
                s.thrown = std::current_exception();
                s.die();
            }
        }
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

    void drop(const ArmMaintenance& m) const {
        if (caches && m.what == ArmMaintenance::What::Code)
            caches->drop_code(index, m.line);  // of translations they know already: `forget`
        if (m.what == ArmMaintenance::What::Translations) {
            must(uc_vita_drop(get(), m.line ? UC_VITA_DROP_PAGE : UC_VITA_DROP_TRANSLATIONS, m.line.value_or(0)),
                 "drop translations");
        } else if (!m.line) {
            // The guest does this hundreds of times a second and hardly any code has
            // changed: what is still translated from the same bytes may stay.
            must(uc_vita_drop(get(), UC_VITA_DROP_CHANGED, 0), "drop changed code");
        } else {
            // The same memory may be mapped at several addresses, and Unicorn keeps
            // the code it translated from each of them apart.
            const Addr at = *m.line & kLineMask;
            const std::uint8_t* host = nullptr;
            for (const RamRange& r : shared->ram) {
                if (at >= r.base && at - r.base < r.size)
                    host = r.host + (at - r.base);
            }
            for (const RamRange& r : shared->ram) {
                if (host && host >= r.host && host < r.host + r.size) {
                    must(uc_vita_drop(get(), UC_VITA_DROP_LINE, r.base + static_cast<Addr>(host - r.host)),
                         "drop line");
                }
            }
        }
    }

    // Between two instructions, with Unicorn not running.
    void do_operations() {
        const std::vector<Operation> now = std::move(operations);
        operations.clear();
        for (const Operation& op : now) {
            if (op.here) {
                drop(op.what);
                if (caches && op.shared && op.what.what == ArmMaintenance::What::Code) {
                    for (unsigned n = 0; n < ArmCaches::kCores; n++)
                        caches->drop_code(n, op.what.line);
                }
            }
        }
        for (const Operation& op : now) {
            if (op.shared && owner->on_shared_maintenance && !thrown) {
                try {
                    const Pass pass(*this, apart);  // else whoever runs it has the lock
                    owner->on_shared_maintenance(op.what);
                } catch (...) {
                    thrown = std::current_exception();
                }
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
        diag.stop("bus fault", at,
                  "core " + std::to_string(index) + ": " + access_name(f.access) + " of " + std::to_string(f.size) +
                      " bytes at " + hex_digits(f.addr) + " (" + bus.region_name(f.addr) + ")");
    }

    // Before a device access: the instructions completed so far are counted, so the
    // access is seen in its place, and the bus and the report learn where the core is.
    std::uint32_t before_access() {
        reached_bus = true;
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
        waited_now += std::uint64_t{read_cost} * kParts;
        waits = true;
        uc_emu_stop(get());
    }

    std::uint32_t bus_read(Addr addr, unsigned size) {
        std::uint32_t value = 0;
        if (dead)
            return value;
        const Pass pass(*this);
        try {
            const std::uint32_t at = before_access();
            BusFault f;
            if (!diag.stopped() && !bus.read(addr, size, value, &f) &&
                !(owner->on_unanswered && owner->on_unanswered(f, value)))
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
        const Pass pass(*this);
        try {
            const std::uint32_t at = before_access();
            BusFault f;
            if (!diag.stopped() && !bus.write(addr, size, value, &f) &&
                !(owner->on_unanswered && owner->on_unanswered(f, value)))
                fault(f, at);
            if (diag.stopped())  // the fault, a device that stops the run itself, or a stuck wait
                cut();
        } catch (...) {
            thrown = std::current_exception();
            cut();
        }
    }

    // Code pages against what they were translated from. It is some megabytes each time, and the core waits: so several
    // threads do it. Nobody writes to them meanwhile who would not with one.
    static void on_compare(const void* const* held, const void* const* there, std::uint32_t count,
                           std::uint8_t* differs, void* user) {
        constexpr std::uint32_t kSome = 64;
        const auto some = [&](unsigned /*worker*/, std::size_t n) {
            const auto from = static_cast<std::uint32_t>(n * kSome);
            for (std::uint32_t i = from; i < std::min(count, from + kSome); i++)
                differs[i] = std::memcmp(held[i], there[i], kPage) != 0;
        };
        const std::size_t parts = (count + kSome - 1) / kSome;
        Workers* const workers = parts > 1 ? static_cast<Shared*>(user)->workers() : nullptr;
        if (workers) {
            workers->run(parts, some);
            return;
        }
        for (std::size_t n = 0; n < parts; n++)
            some(0, n);
    }

    // These three are called from Unicorn's C and generated code: no exception may
    // leave them.
    static std::uint64_t on_read(uc_engine* /*unused*/, std::uint64_t offset, unsigned size, void* user) {
        const Gap& g = *static_cast<const Gap*>(user);
        const Back back(g.shared);
        return back.core().bus_read(g.base + static_cast<Addr>(offset), size);
    }
    static void on_write(uc_engine* /*unused*/, std::uint64_t offset, unsigned size, std::uint64_t value, void* user) {
        const Gap& g = *static_cast<const Gap*>(user);
        const Back back(g.shared);
        back.core().bus_write(g.base + static_cast<Addr>(offset), size, static_cast<std::uint32_t>(value));
    }
    // Code is fetched only from RAM given to map_ram: anywhere else is a stop, at the
    // address the core tried to execute. The instruction there never began.
    static bool on_bad_fetch(uc_engine* /*unused*/, uc_mem_type /*unused*/, std::uint64_t address, int size,
                             std::int64_t /*unused*/, void* user) {
        const Back back(user);
        Impl& s = back.core();
        const Pass pass(s);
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
    bool wakes(unsigned n) const {
        return line[n] && !(asleep == Asleep::Event && read_reg(UC_ARM_REG_CPSR) & (n ? kCpsrFiq : kCpsrIrq));
    }
    bool stays_asleep() const {
        return asleep != Asleep::No && !(asleep == Asleep::Event && event) && !wakes(0) && !wakes(1);
    }

    // So many clocks, and then as far as the next branch, but not more than `most`.
    RunResult run(std::uint64_t count, std::uint64_t most) {
        if (diag.stopped())
            return RunResult{0, StopReason::Fault};
        if (most == 0)
            return RunResult{0, StopReason::Budget};
        // From here on in parts of a clock, and the part that has gone already is one of them.
        const auto parts = [this](std::uint64_t clocks) {
            return clocks ? std::min(clocks, kLongestRun) * kParts - spent % kParts : 0;
        };
        // The first instruction is the last one that begins, if it takes a part or more.
        count = one ? 1 : parts(count);
        most = one ? 1 : parts(most);
        if (asleep != Asleep::No) {
            if (stays_asleep())
                return RunResult{0, StopReason::Sleep};
            const bool fiq = wakes(1);
            const bool by_event = asleep == Asleep::Event && event;
            asleep = Asleep::No;
            if (by_event)
                event = false;  // what the wfe was waiting for
            say([&] {
                return by_event ? std::string("wake: event")
                                : "wake: " + std::string(fiq ? "FIQ" : "IRQ") + " line high";
            });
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

        const bool learns = shared->waits && shared->caches;
        if (shared->waits != shared->learnt || learns != shared->learns) {
            shared->learnt = shared->waits;
            shared->learns = learns;
            must(uc_vita_set_blocks(get(), learns ? &on_block : nullptr, shared.get()), "blocks");
        }
        if (shared->cost != shared->cost_in_code) {
            shared->cost_in_code = shared->cost;
            must(uc_vita_set_cost(get(), &on_cost, shared.get()), "costs");
        }

        if (shared->caches != caches || (caches && caches->checked() != memory.pc))
            have_caches();
        if (shared->watch != shared->watch_in_code) {
            shared->watch_in_code = shared->watch;
            must(uc_vita_set_ways(get(), shared->watch ? &on_way : nullptr, nullptr), "branches");
        }

        budget = most;
        begun = 0;
        waited_now = 0;
        reported = 0;
        waits = dead = bad_fetch = sent_event = ended = reached_bus = false;
        exceptions = 0;
        thrown.reset();

        uc_err err = UC_ERR_OK;
        int halted = 0;
        std::uint64_t done = 0;
        for (;;) {
            if (gate && !apart)
                gate->go_in();
            running = true;
            shared->runs = this;
            const std::uint64_t gone = done + waited_now;
            std::int64_t left = 0;
            std::uint64_t ran = 0;
            budget = most - waited_now;
            err = uc_vita_run(get(), count > gone ? count - gone : 0, most - gone, &left, &ran);
            if (gate && !apart)
                gate->come_out();
            running = false;
            done = budget - static_cast<std::uint64_t>(left);
            begun += ran;
            must(uc_vita_halted(get(), &halted), "halted");
            if (bad_fetch)  // the program counter is left on what could not be fetched
                write_reg(UC_ARM_REG_PC, fetch_pc | ((read_reg(UC_ARM_REG_CPSR) & kCpsrThumb) ? 1u : 0u));
            const bool maintained = !operations.empty() || (to_count && !shared->counting);
            do_operations();
            if (to_count)
                set_counting(true);
            // A stop that was only for something the guest invalidated, or for a device: go on.
            const bool waited_here = std::exchange(waits, false);
            if ((maintained || waited_here) && done + waited_now < (waited_now ? count : most) && !sent_event &&
                !ended && !dead && !halted && !thrown && err == UC_ERR_OK && !diag.stopped())
                continue;
            break;
        }
        spent += done + waited_now;
        instructions += begun;
        const Pass pass(*this, apart);  // else whoever runs it has the lock
        if (begun > reported)
            diag.note_instructions(begun - reported);
        if (thrown)
            std::rethrow_exception(*thrown);
        if (!refused.empty())
            diag.stop("unmodelled system register", read_reg(UC_ARM_REG_PC), std::exchange(refused, {}));
        if (err != UC_ERR_OK && !diag.stopped()) {
            diag.stop("cpu error", read_reg(UC_ARM_REG_PC),
                      "core " + std::to_string(index) + ": the translator gave up: " + uc_strerror(err));
        }

        if (diag.stopped())
            return RunResult{begun, StopReason::Fault};
        if (halted) {
            // The core ran wfi or wfe (perhaps as the last instruction of the count).
            // Unicorn forgets the halt when it is started again, so it is remembered here.
            asleep = halted == 2 ? Asleep::Event : Asleep::Interrupt;
            say([&] {
                return std::string("sleep: ") + (halted == 2 ? "wfe" : "wfi") + " at " + hex_digits(progress().pc);
            });
            return RunResult{begun, StopReason::Sleep};
        }
        if (sent_event || ended || done + waited_now >= count)
            return RunResult{begun, StopReason::Budget};
        // Unicorn has no other reason to return. If it finds one, that is not a sleep.
        diag.stop("cpu error", read_reg(UC_ARM_REG_PC),
                  "core " + std::to_string(index) + ": the translator stopped with nothing asking it to");
        return RunResult{begun, StopReason::Fault};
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
        for (const Impl::RamRange& r : s.ram) {
            if (r.base == base && r.host == host && r.size == size)
                return;
        }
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

bool ArmCore::set_parallel() { return uc_vita_set_parallel(impl_->shared->uc) == UC_ERR_OK; }
bool ArmCore::can_be_parallel() {
#if defined(__GNUC__) && (defined(__aarch64__) || defined(__x86_64__))
    return true;
#else
    return false;  // no atomic access of 64 bits for Unicorn: patch 0052
#endif
}
void ArmCore::set_gate(ArmGate* gate, bool apart) {
    impl_->gate = gate;
    impl_->apart = gate && apart;
}
RunResult ArmCore::run(std::uint64_t clocks) { return impl_->run(clocks, clocks); }
RunResult ArmCore::run_to_branch(std::uint64_t count, std::uint64_t most) {
    return impl_->run(std::min(count, most), most);
}

void ArmCore::set_stops(std::vector<std::uint32_t> places) {
    std::ranges::sort(places);
    const auto twice = std::ranges::unique(places);
    places.erase(twice.begin(), twice.end());
    must(uc_vita_set_stops(impl_->get(), places.data(), static_cast<std::uint32_t>(places.size()), &Impl::on_stop,
                           impl_->shared.get()),
         "stops");
}

void ArmCore::watch_memory(const std::vector<ArmWatched>& all) {
    std::vector<uc_vita_watched> raw;
    raw.reserve(all.size());
    for (const ArmWatched& w : all)
        raw.push_back({w.from, w.size, (w.reads ? 1 : 0) | (w.writes ? 2 : 0)});
    must(uc_vita_watch_memory(impl_->get(), raw.data(), static_cast<std::uint32_t>(raw.size())), "watched memory");
    impl_->drop({ArmMaintenance::What::Translations, {}});
}

RunResult ArmCore::step() {
    Impl& s = *impl_;
    for (int n = 0; n < 2; n++)
        must(uc_vita_set_line(s.get(), n, 0), "interrupt line");
    s.one = true;
    RunResult result;
    try {
        result = s.run(1, 1);
    } catch (...) {
        s.one = false;
        throw;
    }
    s.one = false;
    for (int n = 0; n < 2; n++)
        must(uc_vita_set_line(s.get(), n, s.line[n] ? 1 : 0), "interrupt line");
    return result;
}

std::uint64_t ArmCore::wide_reg(unsigned n) const {
    std::uint64_t value = 0;
    must(uc_reg_read(impl_->get(), UC_ARM_REG_D0 + static_cast<int>(n), &value), "read register");
    return value;
}
void ArmCore::set_wide_reg(unsigned n, std::uint64_t value) {
    must(uc_reg_write(impl_->get(), UC_ARM_REG_D0 + static_cast<int>(n), &value), "write register");
}
std::uint32_t ArmCore::fpscr() const { return impl_->read_reg(UC_ARM_REG_FPSCR); }
void ArmCore::set_fpscr(std::uint32_t value) { impl_->write_reg(UC_ARM_REG_FPSCR, value); }
void ArmCore::set_cpsr(std::uint32_t value) { impl_->write_reg(UC_ARM_REG_CPSR, value); }

std::optional<std::uint32_t> ArmCore::physical(std::uint32_t address) const {
    std::uint32_t page = 0;
    if (uc_vita_physical(impl_->get(), address, &page) != UC_ERR_OK)
        return std::nullopt;
    return page | static_cast<std::uint32_t>(address & (kPage - 1));
}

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
std::uint64_t ArmCore::clocks() const { return impl_->now() / kParts; }
void ArmCore::set_cost(ArmCost each, unsigned device_read) {
    impl_->shared->cost = each;
    impl_->read_cost = device_read;
}
void ArmCore::set_caches(ArmCaches* caches) { impl_->shared->caches = caches; }
void ArmCore::set_waits(ArmWaits* waits) { impl_->shared->waits = waits; }
void ArmCore::set_watch(bool on) { impl_->shared->watch = on; }
void ArmCore::watch_ways(bool on) { must(uc_vita_watch_ways(impl_->get(), on ? 1 : 0), "branches"); }

ArmWays ArmCore::ways() const {
    using K = ArmWay::Kind;
    uc_vita_way raw[UC_VITA_WAYS];
    ArmWays w;
    static_assert(std::tuple_size_v<decltype(w.all)> == UC_VITA_WAYS);
    std::uint32_t last = 0;
    int state = 0;
    must(uc_vita_ways(impl_->get(), raw, &last, &state), "branches");
    w.last = last;
    w.on = state & 1;
    if (state & 2)  // it has just run, and nothing after it
        raw[last].to = pc() | (cpsr() & kCpsrThumb ? 1 : 0);
    for (std::size_t n = 0; n < w.all.size(); n++) {
        const uc_vita_way& r = raw[n];
        ArmWay& way = w.all[n];
        way.kind = static_cast<K>(r.what & UC_VITA_WAY_KIND);
        if (way.kind == K::None)
            continue;
        way.link = r.what & UC_VITA_WAY_LINK;
        way.wide = r.what & UC_VITA_WAY_WIDE;
        way.exception = static_cast<std::uint8_t>(r.what >> UC_VITA_WAY_NUMBER_SHIFT);
        way.from = r.from;
        way.to = way.kind == K::Branch ? r.aims : r.to;
        way.space = r.space;
        const std::uint32_t next = r.from + (!(r.from & 1) || way.wide ? 4 : 2);
        way.taken = way.kind == K::Branch ? r.to == r.aims
                                          : way.kind != K::Indirect || r.what & UC_VITA_WAY_ALWAYS || r.to != next;
    }
    return w;
}

std::uint32_t ArmCore::watch_float(std::uint32_t flags) {
    must(uc_vita_watch_float(impl_->get(), flags), "floating-point flags");
    return flags ? impl_->read_reg(UC_ARM_REG_FPSCR) & flags & 0x0800'009F : 0;
}
unsigned ArmCore::hinted(unsigned cost, const ArmHint& hint) {
    return cost | std::min<unsigned>(hint.slack / kSlackUnit, kSlackMask) << UC_VITA_COST_HINT_SHIFT |
           (hint.blocks ? kBlocks : 0u) << UC_VITA_COST_HINT_SHIFT |
           static_cast<unsigned>(hint.branch) << UC_VITA_COST_BRANCH_SHIFT;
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
bool ArmCore::stays_asleep() const { return impl_->stays_asleep(); }
bool ArmCore::reached_bus() const { return impl_->reached_bus; }
bool ArmCore::halted() const { return impl_->asleep != Impl::Asleep::No; }
bool ArmCore::secure() const { return impl_->secure(); }
std::uint32_t ArmCore::sysreg(unsigned cp, unsigned opc1, unsigned crn, unsigned crm, unsigned opc2,
                              bool secure_bank) const {
    return impl_->sysreg(cp, opc1, crn, crm, opc2, secure_bank);
}
unsigned ArmCore::index() const { return impl_->index; }

}  // namespace vitaemu
