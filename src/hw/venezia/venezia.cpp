#include "hw/venezia/venezia.h"

#include <algorithm>
#include <string>
#include <utility>

#include "cpu/mep/mep.h"
#include "hw/register_list.h"
#include "hw/venezia/cabac_unit.h"
#include "hw/venezia/video_unit.h"

namespace vitaemu {

namespace {
constexpr Addr kBack = 0x010, kRing = 0x110;               // a word for each slot
constexpr Addr kImage = 0x0080'0000, kImageSize = 0x80'0000;
constexpr Addr kCached = 0x1800'0000, kCachedEnd = 0xC000'0000;  // physical addresses as they are
constexpr Addr kPublic = 0xC000'0000, kPublicSize = 0x0800'0000;
constexpr Addr kUncached = 0xF000'0000, kUncachedSize = 0x0200'0000;
constexpr Addr kNmiVector = 0, kNmiVectorSize = 0x10;
constexpr Addr kWork = 0x004E'0000, kWorkSize = 0x1'0000;  // the RAM the cores share
constexpr Addr kLocks = 0x004F'D000;
constexpr Addr kCabac = 0x004E'8000, kCabacBuffers = 0x014E'8800;  // its registers lie in the shared RAM's range
constexpr Addr kCacheLine = 0x004B'0000, kCache = 0x004F'0000, kCalls = 0x004F'1000;
constexpr Addr kDoorbells = 0xE310'6000;
constexpr Addr kVideo = 0x004F'5000;
constexpr unsigned kDoorbellChannel = 15, kEachOtherChannel = 17, kVideoChannel = 21;
constexpr std::uint32_t kFirstId = 0x0030'0500;
}  // namespace

// The doorbells from the cores' side: what the ARM rings they clear, and the other way.
class Venezia::Bells : public Device {
public:
    explicit Bells(Venezia& owner) : owner_(owner) {}
    const char* name() const override { return "doorbells"; }
    std::uint32_t read(Addr offset, unsigned size) override { return owner_.read(offset, size); }
    void write(Addr offset, unsigned size, std::uint32_t value) override {
        if (size == 4 && !(offset & 3)) {
            if (offset >= kBack && offset < kBack + 4 * kSlots) {
                const unsigned slot = (offset - kBack) / 4;
                return owner_.set_back(slot, owner_.back_[slot] | value);
            }
            if (offset >= kRing && offset < kRing + 4 * kSlots) {
                const unsigned slot = (offset - kRing) / 4;
                return owner_.set_ring(slot, owner_.ring_[slot] & ~value);
            }
        }
        throw UnmappedOffset(name(), offset);
    }

private:
    Venezia& owner_;
};

struct Venezia::Cores {
    explicit Cores(Venezia& owner);
    void set_irq(unsigned core, unsigned channel, bool level) {
        cpu[core]->set_irq(channel, level);
        if (cpu[core].get() != turns.core() && !cpu[core]->stays_asleep())
            turns.end_step();
    }
    bool others_sleep(unsigned than) const {
        for (unsigned core = 0; core < kCores; core++)
            if (core != than && !cpu[core]->stays_asleep())
                return false;
        return true;
    }
    void set_irq_of_all(unsigned channel, bool level) {
        for (unsigned core = 0; core < kCores; core++)
            set_irq(core, channel, level);
    }

    MepTurns& turns;
    Bus bus;
    std::array<std::unique_ptr<MepCpu>, kCores> cpu;
};

// Sixteen locks, each taken by reading it: 0 is found by the one that gets it, who gives it
// back by writing 0. Beside them is a timer that counts the clock and never stops, and the
// counters: the clocks that passed while they run, and for each core those it was awake.
class Venezia::Locks : public Device {
public:
    explicit Locks(const Venezia& owner) : owner_(owner) {}
    const char* name() const override { return "venezia's locks"; }

    std::uint32_t read(Addr offset, unsigned size) override {
        if (size == 4 && offset == kTimer)
            return static_cast<std::uint32_t>(now(kCores));
        if (size == 4 && offset == kChosen)
            return chosen_;
        if (size == 4 && offset == kCounting)
            return counting_;
        if (size == 4 && offset == kClocks)
            return static_cast<std::uint32_t>(counted(kCores));
        if (size == 4 && offset >= kAwake && offset < kAwake + 8 * kCores && offset % 8 == 0)
            return static_cast<std::uint32_t>(counted((offset - kAwake) / 8));
        return std::exchange(lock(offset, size), 1);
    }
    void write(Addr offset, unsigned size, std::uint32_t value) override {
        if (size == 4 && offset == kChosen && value < 2u << kCores) {
            settle();
            chosen_ = value;
            return;
        }
        if (size == 4 && offset == kCounting && (value <= 1 || value == 3)) {  // 2 clears them first
            settle();
            if (value & 2)
                kept_ = {};
            counting_ = value & 1;
            return;
        }
        if (value != 0)
            throw UnmappedOffset(name(), offset);
        lock(offset, size) = 0;
    }

private:
    static constexpr Addr kTimer = 0x80, kChosen = 0x540, kClocks = 0x548, kCounting = 0x568, kAwake = 0x580;

    // The clock, or what core `n` has run of it.
    std::uint64_t now(unsigned n) const {
        return (n == kCores ? owner_.turn_began_ + owner_.turns_.core()->instructions() : owner_.running_->cpu[n]->instructions()) * kClocksOf16 / 16;
    }
    std::uint64_t counted(unsigned n) const { return kept_[n] + (counting_ && (chosen_ >> n & 1) ? now(n) - since_[n] : 0); }
    void settle() {
        for (unsigned n = 0; n <= kCores; n++) {
            kept_[n] = counted(n);
            since_[n] = now(n);
        }
    }
    std::uint32_t& lock(Addr offset, unsigned size) {
        if (size != 4 || offset % 4 != 0 || offset / 4 >= taken_.size())
            throw UnmappedOffset(name(), offset);
        return taken_[offset / 4];
    }

    const Venezia& owner_;
    std::array<std::uint32_t, 16> taken_ = {};
    std::uint32_t chosen_ = 0, counting_ = 0;            // a bit for each core, then one for the clock
    std::array<std::uint64_t, kCores + 1> kept_ = {}, since_ = {};
};

// The interrupts the cores raise for each other.
class Venezia::Calls : public Device {
public:
    explicit Calls(Cores& cores) : cores_(cores) {}
    const char* name() const override { return "calls between venezia's cores"; }

    std::uint32_t read(Addr offset, unsigned size) override {
        const Which w = which(offset, size);
        return w.reg == kCallers ? w.set.callers : w.reg == kHeard ? w.set.heard : 0;
    }

    void write(Addr offset, unsigned size, std::uint32_t value) override {
        const Which w = which(offset, size);
        if (w.reg == kCallers && value == 0) {
            w.set.callers = 0;
        } else if (w.reg == kHeard && value < 1u << kCores) {
            w.set.heard = value;
        } else if (w.reg == kCall && value < 1u << kCores && (w.bank == 0 || value == 0)) {
            for (unsigned to = 0; to < kCores; to++)
                if (value >> to & 1) {
                    sets_[0][to].callers |= 1u << w.core;
                    raise(to);
                }
        } else {
            throw UnmappedOffset(name(), offset);
        }
        if (w.bank == 0)
            raise(w.core);
    }

private:
    // A core's own registers, 0x20 bytes: who called it (0 is written when it has seen
    // that), whom it hears, and whom it calls. There is a second set of them for each core,
    // which nobody has been seen to call with.
    static constexpr Addr kCallers = 0, kHeard = 8, kCall = 0x10, kSecond = 0x800;
    struct Set {
        std::uint32_t callers = 0, heard = 0;
    };
    struct Which {
        unsigned bank, core;
        Addr reg;
        Set& set;
    };

    Which which(Addr offset, unsigned size) {
        const unsigned bank = static_cast<unsigned>(offset / kSecond), core = static_cast<unsigned>(offset % kSecond / 0x20);
        const Addr reg = offset & 0x1F;
        if (size != 4 || bank > 1 || core >= kCores || (reg != kCallers && reg != kHeard && reg != kCall))
            throw UnmappedOffset(name(), offset);
        return {bank, core, reg, sets_[bank][core]};
    }
    void raise(unsigned core) { cores_.set_irq(core, kEachOtherChannel, (sets_[0][core].callers & sets_[0][core].heard) != 0); }

    Cores& cores_;
    std::array<std::array<Set, kCores>, 2> sets_ = {};
};

Venezia::Cores::Cores(Venezia& owner) : turns(owner.turns_) {
    const VeneziaWindows w = owner.windows ? owner.windows() : VeneziaWindows{};
    // What is RAM of `size` bytes at physical `from`, at the cores' address `at`.
    const auto map = [&](Addr at, Addr from, std::uint64_t size, const char* what) {
        for (const Memory& m : owner.memory_) {
            const std::uint64_t first = std::max<std::uint64_t>(from, m.base);
            const std::uint64_t end = std::min<std::uint64_t>(from + size, std::uint64_t{m.base} + m.ram->bytes().size());
            if (first < end)
                bus.map_ram(static_cast<Addr>(at + (first - from)), m.ram, static_cast<std::size_t>(first - m.base), static_cast<std::size_t>(end - first), what);
        }
    };
    map(kImage, w.image, kImageSize, "image");
    map(kCached, kCached, kCachedEnd - kCached, "memory");
    for (unsigned n = 0; n < 4; n++) {
        map(kPublic + n * kPublicSize, w.public_memory[n], kPublicSize, "public memory");
        map(kUncached + n * kUncachedSize, w.uncached[n], kUncachedSize, "uncached memory");
    }
    constexpr Addr kBelow = kCabac - kWork, kAbove = kBelow + CabacUnit::kSize;
    bus.map_ram(kWork, owner.work_, 0, kBelow, "work ram");
    bus.map_ram(kWork + kAbove, owner.work_, kAbove, kWorkSize - kAbove, "work ram");
    const auto bins = std::make_shared<Ram>(CabacUnit::kBuffersSize);
    bus.map_ram(kCabacBuffers, bins, 0, CabacUnit::kBuffersSize, "CABAC buffers");
    // The firmware writes on from here when a picture does not fit; what a console has there is not known.
    bus.map_device(kCabacBuffers + CabacUnit::kBuffersSize, 0x1000, std::make_shared<RegisterList>("behind venezia's CABAC buffers: a picture larger than its level allows", std::map<Addr, RegisterList::Kind>{}));
    bus.map_device(kCabac, CabacUnit::kSize, std::make_shared<CabacUnit>(bins));
    bus.map_ram(kNmiVector, std::make_shared<Ram>(kNmiVectorSize), 0, kNmiVectorSize, "nmi vector");
    // The level 2 cache: what is written back or dropped of one line of 256 bytes, or of all,
    // is done at once, for nothing is kept from memory here.
    using Kind = RegisterList::Kind;
    bus.map_device(kCacheLine, 0x100, std::make_shared<RegisterList>("venezia's cache, a line", std::map<Addr, RegisterList::Kind>{{0x80, Kind::WriteOnly}}));
    bus.map_device(kCache, 0x20, std::make_shared<RegisterList>("venezia's cache", std::map<Addr, RegisterList::Kind>{
        {0x00, Kind::ReadWrite}, {0x04, Kind::Starts}, {0x0C, Kind::ReadZero}, {0x10, Kind::ReadWrite}, {0x14, Kind::ReadWrite}, {0x18, Kind::ReadWrite}}));
    bus.map_device(kLocks, 0x1000, std::make_shared<Locks>(owner));
    bus.map_device(kCalls, 0x1000, std::make_shared<Calls>(*this));
    // Whichever core has the channel enabled hears the macroblock unit.
    bus.map_device(kVideo, 0x400, std::make_shared<VideoUnit>(bus, [this](bool level) { set_irq_of_all(kVideoChannel, level); }));
    bus.map_device(kDoorbells, 0x1000, std::make_shared<Bells>(owner));
    bus.set_observer(&owner.diag_);
    for (unsigned n = 0; n < kCores; n++) {
        cpu[n] = std::make_unique<MepCpu>(bus, owner.diag_);
        cpu[n]->media_core = true;
        cpu[n]->ctrl[mepreg::id] = kFirstId | n << 16;
        cpu[n]->ctrl[mepreg::cfg] = 0;
        cpu[n]->set_pc(kImage);
    }
}

Venezia::Venezia(std::vector<Memory> memory, Diagnostics& diag, unsigned first_processor)
    : memory_(std::move(memory)), diag_(diag), first_processor_(first_processor),
      work_(std::make_shared<Ram>(kWorkSize)) {}

Venezia::~Venezia() = default;

void Venezia::hold(bool held) {
    if (held == !running_)
        return;
    if (held) {
        running_.reset();
        for (unsigned slot = 0; slot < kSlots; slot++) {
            ring_[slot] = 0;
            set_back(slot, 0);
        }
        return;
    }
    running_ = std::make_unique<Cores>(*this);
    diag_.event(Channel::Event, "venezia: its cores start");
    if (on_work)
        on_work();
}

void Venezia::set_ring(unsigned slot, std::uint32_t value) {
    ring_[slot] = value;
    if (running_)
        running_->set_irq_of_all(kDoorbellChannel, std::any_of(ring_.begin(), ring_.end(), [](std::uint32_t r) { return r != 0; }));
}

void Venezia::set_back(unsigned slot, std::uint32_t value) {
    const bool was = back_[slot] != 0;
    back_[slot] = value;
    if (was != (value != 0) && on_interrupt)
        on_interrupt(slot, value != 0);
}

RunResult Venezia::run(std::uint64_t count) {
    if (!running_)
        return {0, StopReason::Sleep};
    const unsigned selected = diag_.selected_processor();
    const std::uint64_t began = clock ? clock() : instructions_;
    StopReason reason = StopReason::Budget;
    turns_.begin(count);
    while (!turns_.over() && reason == StopReason::Budget) {
        std::uint64_t most = 0;
        bool asleep = true;
        for (unsigned n = 0; n < kCores && reason != StopReason::Fault; n++) {
            if (running_->cpu[n]->stays_asleep())
                continue;
            diag_.select_processor(first_processor_ + n);
            diag_.set_processor_running(first_processor_ + n, true);
            const bool alone = most == 0 && turns_.may_run_on() && running_->others_sleep(n);
            turn_began_ = began + turns_.done() - running_->cpu[n]->instructions();
            const RunResult r = turns_.run(*running_->cpu[n], alone ? turns_.left() : turns_.step());
            most = std::max(most, r.cycles);
            asleep = asleep && r.reason == StopReason::Sleep;
            if (r.reason == StopReason::Sleep)
                diag_.set_processor_running(first_processor_ + n, false);
            if (r.reason == StopReason::Fault)
                reason = StopReason::Fault;
        }
        turns_.pass(most);
        // One may have been woken by another after its turn.
        if (reason == StopReason::Budget && asleep && stays_asleep())
            reason = StopReason::Sleep;
    }
    diag_.select_processor(selected);
    const std::uint64_t done = turns_.done();
    turns_.begin(0);
    instructions_ += done;
    return {done, reason};
}

bool Venezia::stays_asleep() const {
    return !running_ || std::all_of(running_->cpu.begin(), running_->cpu.end(), [](const auto& cpu) { return cpu->stays_asleep(); });
}

std::uint32_t Venezia::read(Addr offset, unsigned size) {
    if (size == 4 && !(offset & 3)) {
        if (offset >= kBack && offset < kBack + 4 * kSlots)
            return back_[(offset - kBack) / 4];
        if (offset >= kRing && offset < kRing + 4 * kSlots)
            return ring_[(offset - kRing) / 4];
    }
    throw UnmappedOffset(name(), offset);
}

void Venezia::write(Addr offset, unsigned size, std::uint32_t value) {
    if (size == 4 && !(offset & 3)) {
        if (offset >= kBack && offset < kBack + 4 * kSlots) {  // ones clear
            const unsigned slot = (offset - kBack) / 4;
            return set_back(slot, back_[slot] & ~value);
        }
        if (offset >= kRing && offset < kRing + 4 * kSlots) {
            if (!running_)
                return diag_.stop("venezia", "doorbell " + std::to_string((offset - kRing) / 4) + " rings, and nobody is there to hear it");
            set_ring((offset - kRing) / 4, ring_[(offset - kRing) / 4] | value);
            if (value && on_work)
                on_work();
            return;
        }
    }
    throw UnmappedOffset(name(), offset);
}

}  // namespace vitaemu
