#include "hw/vip/vip.h"

#include <algorithm>
#include <utility>

#include "cpu/mep/mep.h"
#include "hw/vip/vip_bits.h"
#include "hw/vip/vip_control.h"
#include "hw/vip/vip_scanner.h"
#include "hw/vip/vip_units.h"

namespace vitaemu {
namespace {
constexpr Addr kFrom = 0x50, kTaken = 0xD0, kTo = 0x150;  // a word for each core
constexpr Addr kStart = 0, kImage = 0x0080'0000, kImageSize = 0x10'0000;
constexpr Addr kMemory = 0x2000'0000;
constexpr Addr kMailbox = 0xE310'6000, kLocks = 0xE310'8000, kLocksSize = 0x8000;
constexpr std::size_t kBank0Size = 0x4000, kBank1Size = 0x1'0000;
// The banks' sizes in KB and where the second begins, in 4 KB.
constexpr std::uint32_t kRamConfiguration = kBank0Size / 1024 << 16 | 4 << 12 | kBank1Size / 1024;
constexpr unsigned kMailboxInterrupt = 1;

std::uint64_t clocks(std::uint64_t instructions) { return instructions * Vip::kClocksOf16 / 16; }

class Locks : public Device {
public:
    const char* name() const override { return "the pervasive locks"; }
    std::uint32_t read(Addr offset, unsigned size) override { return std::exchange(lock(offset, size), 1); }
    void write(Addr offset, unsigned size, std::uint32_t value) override {
        if (value != 0)
            throw UnmappedOffset(name(), offset);
        lock(offset, size) = 0;
    }
    void reset() override { taken_ = {}; }

private:
    std::uint32_t& lock(Addr offset, unsigned size) {
        if (size != 4 || offset % 0x1000 > 4 || offset % 4 || offset / 0x1000 >= taken_.size())
            throw UnmappedOffset(name(), offset);
        return taken_[offset / 0x1000];
    }
    std::array<std::uint32_t, 8> taken_ = {};
};
}  // namespace

// The mailbox from a core's side: what it tells the ARM is added, what the ARM told it ends as
// it writes it back.
class Vip::Mailbox : public Device {
public:
    explicit Mailbox(Vip& owner) : owner_(owner) {}
    const char* name() const override { return "the mailbox"; }
    std::uint32_t read(Addr offset, unsigned size) override { return owner_.read(offset, size); }
    void write(Addr offset, unsigned size, std::uint32_t value) override {
        for (unsigned core = 0; core < kCores && size == 4; core++) {
            if (offset == kFrom + 4 * core)
                return owner_.set_from(core, owner_.from_[core] | value);
            if (offset == kTo + 4 * core)
                return owner_.taken(core, value);
        }
        throw UnmappedOffset(name(), offset);
    }

private:
    Vip& owner_;
};

class Vip::TurnedView : public Device {
public:
    explicit TurnedView(std::shared_ptr<Ram> ram) : ram_(std::move(ram)) {}
    const char* name() const override { return "bank 1, turned round"; }
    std::uint32_t read(Addr offset, unsigned size) override {
        std::uint32_t value = 0;
        for (unsigned i = 0; i < size; i++)
            value |= static_cast<std::uint32_t>(at(offset + i)) << 8 * i;
        return value;
    }
    void write(Addr offset, unsigned size, std::uint32_t value) override {
        for (unsigned i = 0; i < size; i++)
            at(offset + i) = static_cast<std::uint8_t>(value >> 8 * i);
    }

private:
    std::uint8_t& at(Addr offset) { return ram_->bytes()[(VipControl::kTurned + offset) ^ 7]; }
    std::shared_ptr<Ram> ram_;
};

namespace {
// The first core's: the start code scanner and the bitstream unit.
class VipParser : public VipControl::Units {
public:
    static constexpr std::size_t kWindow = 0x2000;
    static constexpr unsigned kBitsInterrupt = 5, kReadInterrupt = 6, kWriteInterrupt = 9, kScannerInterrupt = 12;

    VipParser(Ram& bank0, Ram& bank1, Diagnostics& diag, std::function<void(unsigned)> raise)
        : diag_(diag),
          scanner_(bank0.bytes().subspan(kWindow, kWindow), bank1.bytes().subspan(VipControl::kTurned, VipControl::kTurnedSize), [raise] { raise(kScannerInterrupt); }),
          bits_(bank1.bytes(), [raise] { raise(kBitsInterrupt); }, [raise](bool written, unsigned half) { raise((written ? kWriteInterrupt : kReadInterrupt) + half); }) {}

    bool read(std::uint32_t reg, std::uint32_t& value) override {
        return told([&] { value = bits(reg) ? bits_.read(reg) : scanner_.read(reg); }, reg);
    }
    bool write(std::uint32_t reg, std::uint32_t value) override {
        return told([&] { bits(reg) ? bits_.write(reg, value) : scanner_.write(reg, value); }, reg);
    }
    void before_sending(std::uint32_t, std::uint32_t) override {}

private:
    static bool bits(std::uint32_t reg) { return reg >> 12 == 7; }
    template <class Action>
    bool told(Action action, std::uint32_t reg) {
        if (!bits(reg) && reg >> 12 != 9)
            return false;
        try {
            action();
        } catch (const std::exception& e) {
            diag_.stop("vip", e.what());
        }
        return true;
    }
    Diagnostics& diag_;
    VipScanner scanner_;
    VipBits bits_;
};
}  // namespace

struct Vip::Core {
    Core(Vip& owner, unsigned number, const VipWindows& w);

    Bus bus;
    std::shared_ptr<Ram> bank0 = std::make_shared<Ram>(kBank0Size), bank1 = std::make_shared<Ram>(kBank1Size);
    VipControl control;
    std::unique_ptr<VipControl::Units> units;
    MepCpu cpu;
    std::uint64_t turn_began = 0;  // the time as its own count of instructions was 0
};

Vip::Core::Core(Vip& owner, unsigned number, const VipWindows& w)
    : control(number, bus, *bank0, *bank1, w.work), cpu(bus, owner.diag_) {
    const auto map = [&](Addr at, Addr from, std::uint64_t size, const char* what) {
        for (const Memory& m : owner.memory_) {
            const std::uint64_t first = std::max<std::uint64_t>(from, m.base);
            const std::uint64_t end = std::min<std::uint64_t>(from + size, std::uint64_t{m.base} + m.ram->bytes().size());
            if (first < end)
                bus.map_ram(static_cast<Addr>(at + (first - from)), m.ram, static_cast<std::size_t>(first - m.base), static_cast<std::size_t>(end - first), what);
        }
    };
    map(kStart, w.image, kImageSize, "image");
    map(kImage, w.image, kImageSize, "image");
    map(kMemory, kMemory, kMailbox - kMemory, "memory");
    bus.map_ram(VipControl::kBank0, bank0, 0, kBank0Size, "local ram");
    if (number == 0) {
        constexpr Addr kView = VipControl::kTurnedView, kViewEnd = kView + VipControl::kTurnedSize;
        bus.map_ram(VipControl::kBank1, bank1, 0, kView, "local ram 1");
        bus.map_device(VipControl::kBank1 + kView, VipControl::kTurnedSize, std::make_shared<TurnedView>(bank1));
        bus.map_ram(VipControl::kBank1 + kViewEnd, bank1, kViewEnd, kBank1Size - kViewEnd, "local ram 1");
    } else {
        bus.map_ram(VipControl::kBank1, bank1, 0, kBank1Size, "local ram 1");
    }
    bus.map_device(kMailbox, 0x1000, std::make_shared<Mailbox>(owner));
    bus.map_device(kLocks, kLocksSize, owner.locks_);
    bus.set_observer(&owner.diag_);
    control.on_interrupt = [this, &turns = owner.turns_](unsigned n, bool level) {
        cpu.set_irq(n, level);
        if (&cpu != turns.core() && !cpu.stays_asleep())
            turns.end_step();
    };
    control.on_due = [&turns = owner.turns_] { turns.end_step(); };
    const auto raise = [this](unsigned n) { control.raise(n); };
    if (number == 0)
        units = std::make_unique<VipParser>(*bank0, *bank1, owner.diag_, raise);
    else
        units = std::make_unique<VipUnits>(bus, *bank1, w.work, owner.diag_, raise);
    control.units = units.get();
    control.clock = [this] { return clocks(turn_began + cpu.instructions()); };
    cpu.swapped_lanes = cpu.own_vectors = true;
    cpu.control_registers = &control;
    cpu.ctrl[mepreg::id] = number << 16;
    cpu.ctrl[mepreg::rcfg] = kRamConfiguration;
    cpu.ctrl[mepreg::cfg] = 0;
    cpu.set_pc(0);
}

Vip::Vip(std::vector<Memory> memory, Diagnostics& diag, unsigned first_processor)
    : memory_(std::move(memory)), diag_(diag), first_processor_(first_processor), locks_(std::make_shared<Locks>()) {}

Vip::~Vip() = default;

void Vip::hold(bool held) {
    if (held == !running_)
        return;
    if (held) {
        running_.reset();
        to_ = {};
        for (unsigned core = 0; core < kCores; core++)
            set_from(core, 0);
        return;
    }
    const VipWindows w = windows ? windows() : VipWindows{};
    running_ = std::make_unique<std::array<std::unique_ptr<Core>, kCores>>();
    for (unsigned n = 0; n < kCores; n++)
        (*running_)[n] = std::make_unique<Core>(*this, n, w);
    diag_.event(Channel::Event, "vip: its cores start");
    if (on_work)
        on_work();
}

void Vip::set_from(unsigned core, std::uint32_t value) {
    const bool was = from_[core] != 0;
    from_[core] = value;
    if (was != (value != 0) && on_interrupt)
        on_interrupt(core, value != 0);
}

RunResult Vip::run(std::uint64_t count) {
    // How many instructions there are to where a timer is due, from so many on; at least one.
    const auto until = [](std::uint64_t due, std::uint64_t from) {
        const std::uint64_t at = (due * 16 + kClocksOf16 - 1) / kClocksOf16;
        return at > from ? at - from : 1;
    };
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
            Core& core = *(*running_)[n];
            core.control.tick(clocks(began + turns_.done()));
            if (core.cpu.stays_asleep())
                continue;
            diag_.select_processor(first_processor_ + n);
            diag_.set_processor_running(first_processor_ + n, true);
            // Alone it runs on to where a timer of either is due.
            const Core& other = *(*running_)[1 - n];
            std::uint64_t alone = most == 0 && turns_.may_run_on() && other.cpu.stays_asleep() ? turns_.left() : 0;
            for (const auto& c : *running_)
                if (const auto due = c->control.due(); due && alone)
                    alone = *due > clocks(began + turns_.done()) ? std::min(alone, turns_.left_until(until(*due, began + turns_.done()))) : 0;
            core.turn_began = began + turns_.done() - core.cpu.instructions();
            const RunResult r = turns_.run(core.cpu, alone ? alone : turns_.step());
            most = std::max(most, r.cycles);
            asleep = asleep && r.reason == StopReason::Sleep;
            if (r.reason == StopReason::Sleep)
                diag_.set_processor_running(first_processor_ + n, false);
            if (r.reason == StopReason::Fault)
                reason = StopReason::Fault;
        }
        if (reason == StopReason::Budget && std::all_of(running_->begin(), running_->end(), [](const auto& core) { return core->cpu.stays_asleep(); })) {
            // Both sleep: on to where a timer wakes one.
            std::uint64_t rest = 0;
            for (const auto& core : *running_)
                if (const auto due = core->control.due())
                    rest = std::min(rest ? rest : turns_.left(), until(*due, began + turns_.done()));
            most = std::max(most, rest);
        }
        turns_.pass(most);
        if (reason == StopReason::Budget && asleep && stays_asleep())
            reason = StopReason::Sleep;
    }
    diag_.select_processor(selected);
    const std::uint64_t done = turns_.done();
    turns_.begin(0);
    instructions_ += done;
    return {done, reason};
}

void Vip::taken(unsigned core, std::uint32_t bits) {
    to_[core] &= ~bits;
    if (!to_[core])
        (*running_)[core]->control.set_line(kMailboxInterrupt, false);
}

std::uint32_t Vip::pc(unsigned core) const { return running_ ? (*running_)[core]->cpu.pc() : 0; }

bool Vip::stays_asleep() const {
    return !running_ || std::all_of(running_->begin(), running_->end(), [](const auto& core) { return core->cpu.stays_asleep() && !core->control.due(); });
}

std::uint32_t Vip::read(Addr offset, unsigned size) {
    for (unsigned core = 0; core < kCores && size == 4; core++) {
        if (offset == kFrom + 4 * core)
            return from_[core];
        if (offset == kTo + 4 * core)
            return to_[core];
    }
    throw UnmappedOffset(name(), offset);
}

void Vip::write(Addr offset, unsigned size, std::uint32_t value) {
    for (unsigned core = 0; core < kCores && size == 4; core++) {
        if (offset == kTaken + 4 * core || offset == kFrom + 4 * core)  // ones clear in both
            return set_from(core, from_[core] & ~value);
        if (offset == kTo + 4 * core) {
            if (!running_)
                return diag_.stop("vip", "the ARM rings a core, and nobody is there to hear it");
            to_[core] |= value;
            if (value) {
                (*running_)[core]->control.set_line(kMailboxInterrupt, true);
                if (on_work)
                    on_work();
            }
            return;
        }
    }
    throw UnmappedOffset(name(), offset);
}

}  // namespace vitaemu
