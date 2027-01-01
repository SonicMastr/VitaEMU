#include "hw/psp/kermit.h"

#include <algorithm>
#include <format>
#include <utility>

namespace vitaemu {
namespace {

constexpr std::uint64_t kPsPerSecond = 1'000'000'000'000ull;
constexpr Picoseconds kLongestSlice = 1'000'000'000;  // 1 ms: nothing here overflows within it
// The SRAM's access mode that leaves it to the PSP alone (4 at reset, 10 for both).
constexpr std::uint32_t kPspOnly = 0;
constexpr std::uint32_t kAfterReset = 4;

void words_only(Diagnostics& diag, const Device& device, Addr offset, unsigned size) {
    if (size != 4)
        psp_refuse(diag, "unknown access", device.name(), offset, "only words are known");
}

// A line that comes, a load, a store, an instruction; what is not known is as the scratchpad.
constexpr AllegrexClock::Memory kMemory[] = {
    {pspmap::main, 0x10000000, 55, 40, 6, 40, true},
    {pspmap::edram, 0x02000000, 40, 34, 8, 32, false},
    {0, 0xFFFFFFFF, 33, 13, 8, 14, false},
};

}  // namespace

std::span<const AllegrexClock::Memory> psp_memory_clocks() { return kMemory; }

void Kermit::take_time() {
    cpu_->take_time(std::make_unique<AllegrexClock>(psp_memory_clocks()));
    ge_->take_time([this] { return bus_hz(); });
    dma_engine_.take_time(*this, [this] { return bus_hz(); });
}

void Kermit::be_exact() {
    cpu_->exact_vectors(true);
    ge_->be_exact();
    bus_.order_mirrors([this](std::uint32_t offset, bool wide) {
        try {
            return ge_->mirrored(offset, wide);
        } catch (const GeUnknown& e) {
            psp_refuse(diag_, "unknown value", "video RAM", offset, e.what());
        }
    });
}

std::uint64_t Kermit::bus_hz() const {
    const auto [num, den] = sysreg_->pll();
    return std::max<std::uint64_t>(
        1, compat_hz_ * num * dividers_->bus_num() / (std::uint64_t{den} * dividers_->bus_den() * 2));
}

// ---------------------------------------------------------------- the lines, PSP side
//
// 0x00 pending, written off with ones; 0x08 enabled; 0x10-0x1C mode and priority, kept; 0x20
// a bit going from 0 to 1 raises the ARM's interrupt. Offsets from 0xBC300030.

class Kermit::Lines : public Device {
public:
    explicit Lines(Kermit& k) : k_(k) {}
    const char* name() const override { return "PSP lines"; }

    std::uint32_t read(Addr offset, unsigned size) override {
        words_only(k_.diag_, *this, offset, size);
        switch (offset) {
        case 0x00: return k_.pending_;
        case 0x08: return k_.enabled_;
        case 0x10:
        case 0x14:
        case 0x18:
        case 0x1C: return kept_[(offset - 0x10) / 4];
        case 0x20: return k_.trigger_;
        default: psp_refuse(k_.diag_, "unknown register", name(), offset, "read");
        }
    }

    void write(Addr offset, unsigned size, std::uint32_t value) override {
        words_only(k_.diag_, *this, offset, size);
        switch (offset) {
        case 0x00: k_.pending_ &= ~value; break;
        case 0x08: k_.enabled_ = value; break;
        case 0x10:
        case 0x14:
        case 0x18:
        case 0x1C: kept_[(offset - 0x10) / 4] = value; break;
        case 0x20: {
            const std::uint32_t rose = value & ~k_.trigger_;
            k_.trigger_ = value;
            for (unsigned line = 0; line < kLines; line++) {
                if (rose >> line & 1)
                    k_.psp_raise(line);
            }
            break;
        }
        default: psp_refuse(k_.diag_, "unknown register", name(), offset, "write");
        }
        k_.update_lines();
    }

    void reset() override {
        k_.pending_ = k_.enabled_ = k_.trigger_ = 0;
        kept_ = {};
        k_.update_lines();
    }

private:
    Kermit& k_;
    std::array<std::uint32_t, 4> kept_ = {};
};

// ---------------------------------------------------------------- the ARM's side

// 0x000 + 4n raises line n, 0x080 + 4n lets it through.
class Kermit::ArmLines : public Device {
public:
    explicit ArmLines(Kermit& k) : k_(k) {}
    const char* name() const override { return "PSP lines, the ARM's side"; }

    std::uint32_t read(Addr offset, unsigned size) override {
        check(offset, size);
        return offset < 0x80 ? 0 : k_.let_through_[(offset - 0x80) / 4];
    }

    void write(Addr offset, unsigned size, std::uint32_t value) override {
        check(offset, size);
        if (offset >= 0x80) {
            k_.let_through_[(offset - 0x80) / 4] = value;
        } else if (value) {
            k_.arm_raise(offset / 4);
        }
    }

private:
    void check(Addr offset, unsigned size) {
        words_only(k_.diag_, *this, offset, size);
        if (offset >= 0x100 || (offset & 3))
            psp_refuse(k_.diag_, "unknown register", name(), offset, "not a line");
    }
    Kermit& k_;
};

class Kermit::ArmSram : public Device {
public:
    explicit ArmSram(Kermit& k) : k_(k) {}
    const char* name() const override { return "PSP shared SRAM"; }

    std::uint32_t read(Addr offset, unsigned size) override {
        const std::uint8_t* at = bytes(offset, size);
        std::uint32_t value = 0;
        for (unsigned i = 0; i < size; i++)
            value |= std::uint32_t{at[i]} << (8 * i);
        return value;
    }

    void write(Addr offset, unsigned size, std::uint32_t value) override {
        std::uint8_t* at = bytes(offset, size);
        for (unsigned i = 0; i < size; i++)
            at[i] = static_cast<std::uint8_t>(value >> (8 * i));
        k_.cpu_->invalidate_code(pspmap::sram + offset, size);
    }

private:
    std::uint8_t* bytes(Addr offset, unsigned size) {
        if (offset + size > pspmap::sram_size)
            psp_refuse(k_.diag_, "unknown register", name(), offset, "past its end");
        if (k_.access_[1] == kPspOnly)
            psp_refuse(k_.diag_, "unknown access", name(), offset, "the ARM, while the SRAM is the PSP's");
        return k_.bus_.sram()->bytes().data() + offset;
    }
    Kermit& k_;
};

// What the two bridges have to say of their own errors, which they never have here: a status and the words behind it.
namespace {

bool regbus_error_word(Addr offset) { return offset == 0x108 || (offset >= 0x110 && offset < 0x120 && !(offset & 3)); }
bool grab_error_word(Addr offset) { return offset == 0x08 || (offset >= 0x10 && offset < 0x30 && !(offset & 3)); }

}  // namespace

// Five words of access modes; [1] is the SRAM's. 0x10 has no other known use than a write.
class Kermit::ArmRegbus : public Device {
public:
    explicit ArmRegbus(Kermit& k) : k_(k) {}
    const char* name() const override { return "SonyRegbus"; }

    std::uint32_t read(Addr offset, unsigned size) override {
        check(offset, size);
        if (regbus_error_word(offset))
            return 0;
        if (offset >= 0x10)
            psp_refuse(k_.diag_, "unknown register", name(), offset, "read");
        return k_.access_[offset / 4];
    }

    void write(Addr offset, unsigned size, std::uint32_t value) override {
        check(offset, size);
        if (offset > 0x10)
            psp_refuse(k_.diag_, "unknown register", name(), offset, "write");
        if (offset == 4 && value != 0 && value != 4 && value != 10)
            psp_refuse(k_.diag_, "unknown value", name(), offset, "an access mode of the SRAM");
        k_.access_[offset / 4] = value;
    }

private:
    void check(Addr offset, unsigned size) {
        words_only(k_.diag_, *this, offset, size);
        if (offset & 3)
            psp_refuse(k_.diag_, "unknown register", name(), offset, "not a word");
        if (k_.regbus_reset_)
            psp_refuse(k_.diag_, "unknown access", name(), offset, "it is held in reset");
    }
    Kermit& k_;
};

// 0x120 + 4n is bank n (the PSP has the first four).
class Kermit::ArmGrab : public Device {
public:
    explicit ArmGrab(Kermit& k) : k_(k) {}
    const char* name() const override { return "Grab, secure page"; }

    std::uint32_t read(Addr offset, unsigned size) override {
        words_only(k_.diag_, *this, offset, size);
        if (offset >= 0x120 && offset < 0x140 && !(offset & 3)) {
            const unsigned n = (offset - 0x120) / 4;
            return n < pspmap::banks ? k_.bus_.bank(n) : 0;
        }
        if (grab_error_word(offset) || offset == 0x208 || offset == 0x20C)
            return 0;
        psp_refuse(k_.diag_, "unknown register", name(), offset, "read");
    }

    void write(Addr offset, unsigned size, std::uint32_t value) override {
        words_only(k_.diag_, *this, offset, size);
        if (offset >= 0x120 && offset < 0x140 && !(offset & 3)) {
            const unsigned n = (offset - 0x120) / 4;
            if (n >= pspmap::banks) {
                if (value)
                    psp_refuse(k_.diag_, "unknown value", name(), offset, "a bank the PSP does not have");
                return;
            }
            k_.bus_.set_bank(n, value);
            k_.cpu_->invalidate_code(pspmap::main, std::uint64_t{pspmap::banks} * pspmap::bank_size);
        } else {
            psp_refuse(k_.diag_, "unknown register", name(), offset, "write");
        }
    }

private:
    Kermit& k_;
};

// The ports of the PSP and the GPU to the bus. 0x200 and 0x204 stop them for reading and
// writing, a bit for each: 6 and 7 are the PSP's, whose core then waits at its next access;
// 8 to 11 are the GPU's, whose work is over at once. So nothing is ever on its way (0x208,
// 0x20C). The rest is a setting for development kits and two for each port from 8 on.
class Kermit::ArmGrabPorts : public RegisterList {
public:
    explicit ArmGrabPorts(Kermit& k) : RegisterList("grab", registers()), k_(k) {}

    void write(Addr offset, unsigned size, std::uint32_t value) override {
        RegisterList::write(offset, size, value);
        k_.change(k_.ports_stopped_, (peek(kReadStop) | peek(kWriteStop)) & kPspPorts);
    }

private:
    static constexpr Addr kReadStop = 0x200, kWriteStop = 0x204;
    static constexpr std::uint32_t kPspPorts = 0xC0;

    static std::map<Addr, Kind> registers() {
        std::map<Addr, Kind> out = {{kReadStop, Kind::ReadWrite},
                                    {kWriteStop, Kind::ReadWrite},
                                    {0x208, Kind::ReadZero},
                                    {0x20C, Kind::ReadZero},
                                    {0x210, Kind::WriteOnly}};
        for (Addr at = 0; at < 0x30; at += 4) {
            if (grab_error_word(at))
                out.emplace(at, Kind::ReadZero);
        }
        for (Addr port = 0x800; port <= 0xB00; port += 0x100) {
            out.emplace(port + 0x0C, Kind::WriteOnly);
            out.emplace(port + 0x80, Kind::WriteOnly);
        }
        return out;
    }
    Kermit& k_;
};

// ---------------------------------------------------------------- the graphics engine

// Its registers. What the engine will not guess at is a named stop of the run, as for any
// other device; it says so by an exception of its own, which must not go further than here.
class Kermit::GeRegisters : public Device {
public:
    explicit GeRegisters(Kermit& k) : k_(k) {}
    const char* name() const override { return "GE"; }

    std::uint32_t read(Addr offset, unsigned size) override { return k_.ge_->read(offset, size); }
    void write(Addr offset, unsigned size, std::uint32_t value) override {
        try {
            k_.ge_->write(offset, size, value);
        } catch (const GeUnknown& e) {
            k_.diag_.stop("graphics engine",
                          std::format("{}, before {:08x} of the list", e.what(), k_.ge_->read(0x108, 4)));
            throw UnmappedOffset("GE", offset);
        }
    }
    void reset() override { k_.ge_->reset(); }

private:
    Kermit& k_;
};

// ---------------------------------------------------------------- the whole

Kermit::Kermit(Scheduler& scheduler, Diagnostics& diag, std::shared_ptr<Ram> edram, std::vector<PspBus::Memory> memory)
    : scheduler_(scheduler),
      diag_(diag),
      bus_(std::move(edram), memory, diag),
      cpu_(std::make_unique<Allegrex>(bus_.bus(), diag)),
      dma_engine_(bus_, diag),
      interrupts_(std::make_shared<PspInterrupts>(diag)),
      sysreg_(std::make_shared<PspSysreg>(diag)),
      dividers_(std::make_shared<PspDividers>(diag)),
      dmacplus_(std::make_shared<PspDmacPlus>(dma_engine_, *interrupts_, diag)),
      lcdc_(std::make_shared<PspLcdc>(*this, *interrupts_, diag)),
      lcd_dma_(std::make_shared<PspLcdDma>(bus_, std::move(memory), diag)),
      arm_lines_(std::make_shared<ArmLines>(*this)),
      arm_sram_(std::make_shared<ArmSram>(*this)),
      arm_regbus_(std::make_shared<ArmRegbus>(*this)),
      arm_grab_(std::make_shared<ArmGrab>(*this)),
      arm_grab_ports_(std::make_shared<ArmGrabPorts>(*this)) {
    access_.fill(kAfterReset);

    interrupts_->on_output = [this](bool level) { cpu_->set_irq(0, level); };
    sysreg_->on_core_reset = [this] {
        cpu_->reset();
        cpu_->set_irq(0, interrupts_->output());
    };
    dividers_->on_change = [this] { update_clock(); };
    sysreg_->on_pll = [this] { update_clock(); };
    dma_engine_.on_written = [this](Addr at, std::uint64_t size) { cpu_->invalidate_code(at, size); };
    lcdc_->on_vblank = [this] {
        if (!ports_stopped_)
            lcd_dma_->capture(dmacplus_->frame());
    };
    lcd_dma_->on_picture = [this] {
        if (on_picture)
            on_picture();
    };

    bus_.add_device(pspmap::protection, 0x80, psp_protection());
    bus_.add_device(pspmap::sysreg, 0x100, sysreg_);
    bus_.add_device(pspmap::dividers, 0x8, dividers_);
    bus_.add_device(pspmap::interrupts, 0x30, interrupts_);
    bus_.add_device(pspmap::lines, 0x24, std::make_shared<Lines>(*this));
    bus_.add_device(pspmap::timers, 0x140, std::make_shared<PspTimers>(*this, *interrupts_, diag));
    bus_.add_device(pspmap::system_time, 0x14, std::make_shared<PspSystemTime>(*this, *interrupts_, diag));
    bus_.add_device(pspmap::dmacplus, 0x200, dmacplus_);
    bus_.add_device(pspmap::dmac0, 0x200,
                    std::make_shared<PspDmac>(dma_engine_, *interrupts_, pspirq::dmac0, "PSP DMA 0", diag));
    bus_.add_device(pspmap::dmac1, 0x200,
                    std::make_shared<PspDmac>(dma_engine_, *interrupts_, pspirq::dmac1, "PSP DMA 1", diag));
    bus_.add_device(pspmap::memory_control, 0x48, std::make_shared<PspMemoryControl>());
    bus_.add_device(pspmap::lcdc, 0x204, lcdc_);
    bus_.add_device(pspmap::line_timer, 0x28,
                    std::make_shared<PspLineTimer>(*lcdc_, [this] { return sysreg_->timer_source(1); }, diag));
    ge_ = std::make_unique<Ge>(bus_.bus(), scheduler_, [this] { return now(); });
    ge_->on_interrupt = [this](bool level) { interrupts_->set(pspirq::ge, level); };
    ge_->on_alarm_set = [this] {
        if (in_slice_)
            cpu_->end_run();  // the slice was measured without it
    };
    bus_.add_device(pspmap::ge, 0x1000, std::make_shared<GeRegisters>(*this));
    bus_.add_device(pspmap::ge_edram, 0x1000, ge_->edram_control());
    kirk_ = std::make_shared<Kirk>(
        bus_.bus(), [this](bool level) { interrupts_->set(pspirq::kirk, level); }, KeyStore{}, Bytes{}, diag);
    bus_.add_device(pspmap::kirk, Kirk::kSize, kirk_);
    update_clock();
}

void Kermit::set_keys(KeyStore keys, Bytes console_seed) {
    sysreg_->set_serial(console_seed);
    kirk_->set_keys(std::move(keys), std::move(console_seed));
}

// ---------------------------------------------------------------- the lines

void Kermit::update_lines() { interrupts_->set(pspirq::lines, (pending_ & enabled_) != 0); }

// A raise of a line that is not let through is lost, as is one while the PSP is in reset.
void Kermit::arm_raise(unsigned line) {
    if (reset_ || !let_through_[line])
        return;
    pending_ |= 1u << line;
    update_lines();
    work();
}

void Kermit::psp_raise(unsigned line) {
    if (on_arm_interrupt)
        on_arm_interrupt(line);
    if (in_slice_)
        cpu_->end_run();  // the other side may want to answer
}

// ---------------------------------------------------------------- power and time

void Kermit::set_reset(bool held) {
    if (held && !reset_) {
        bus_.reset_devices();
        fresh_ = true;
    }
    change(reset_, held);
}

void Kermit::set_hold(bool held) { change(hold_, held); }

void Kermit::change(bool& what, bool to) {
    const bool was = running();
    what = to;
    if (was || !running())
        return;
    accounted_ = scheduler_.now();  // a core that stood still counted nothing
    if (fresh_) {
        cpu_->reset();
        cpu_->set_irq(0, interrupts_->output());
        fresh_ = false;
    }
    if (on_let_go)
        on_let_go();
    work();
}

void Kermit::set_regbus_reset(bool held) {
    if (held)
        access_.fill(kAfterReset);
    regbus_reset_ = held;
}

void Kermit::work() {
    if (on_work && running())
        on_work();
}

void Kermit::set_compat_clock(std::uint64_t hz) {
    compat_hz_ = hz;
    update_clock();
}

void Kermit::update_clock() {
    // What has run so far ran at the old clock.
    if (in_slice_) {
        slice_from_ = now();
        slice_cycles_ = cpu_->cycles();
        cpu_->end_run();
    }
    const auto [num, den] = sysreg_->pll();
    cpu_->set_clock_hz(
        std::max<std::uint64_t>(1, compat_hz_ * num * dividers_->num() / (std::uint64_t{den} * dividers_->den())));
}

Picoseconds Kermit::now() const {
    if (!in_slice_)
        return scheduler_.now();
    return slice_from_ + (cpu_->cycles() - slice_cycles_) * kPsPerSecond / cpu_->clock_hz();
}

std::uint64_t Kermit::at(Picoseconds when, std::function<void()> fn) {
    const Picoseconds base = scheduler_.now();
    const std::uint64_t id = scheduler_.schedule(when > base ? when - base : 0, [fn = std::move(fn)] {
        try {
            fn();
        } catch (const UnmappedOffset&) {
            return;  // a device refused outside an access; the diagnostics have the reason
        }
    });
    if (in_slice_)
        cpu_->end_run();  // the slice was measured without it
    return id;
}

void Kermit::catch_up(Picoseconds to) {
    if (to <= accounted_)
        return;
    // In two parts, so that a long sleep does not overflow.
    const Picoseconds idle = to - accounted_;
    const Picoseconds ms = kPsPerSecond / 1000;
    const std::uint64_t per_ms = cpu_->clock_hz() / 1000;
    cpu_->pass(idle / ms * per_ms + idle % ms * per_ms / ms);
    accounted_ = to;
}

Kermit::Slice Kermit::run_core(Picoseconds from, std::uint64_t max_cycles) {
    const Picoseconds start = std::max(from, scheduler_.now());
    if (!running())
        return {0, start - from, StopReason::Sleep};
    catch_up(start);
    slice_from_ = start;
    slice_cycles_ = cpu_->cycles();
    in_slice_ = true;
    RunResult result;
    try {
        result = cpu_->run(max_cycles);
    } catch (...) {
        in_slice_ = false;
        throw;
    }
    accounted_ = now();
    in_slice_ = false;
    return {result.cycles, accounted_ - from, result.reason};
}

void Kermit::run(Picoseconds time) {
    const Picoseconds end = scheduler_.now() + time;
    while (scheduler_.now() < end && !diag_.stopped()) {
        Picoseconds slice = std::min({end - scheduler_.now(), scheduler_.until_next_event(), kLongestSlice});
        if (slice && running() && !cpu_->stays_asleep()) {
            const std::uint64_t cycles = (slice * cpu_->clock_hz() + kPsPerSecond - 1) / kPsPerSecond;
            const Slice ran = run_core(scheduler_.now(), cycles);
            if (ran.reason != StopReason::Sleep)
                slice = ran.time;
        }
        scheduler_.advance(slice);
    }
}

}  // namespace vitaemu
