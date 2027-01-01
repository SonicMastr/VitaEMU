#include "hw/psp/psp_system.h"

#include <map>
#include <numeric>

#include "crypto/crypto.h"

namespace vitaemu {
namespace {

void words_only(Diagnostics& diag, const Device& device, Addr offset, unsigned size) {
    if (size != 4)
        psp_refuse(diag, "unknown access", device.name(), offset, "only words are known");
}

}  // namespace

// ---------------------------------------------------------------- the interrupt controller

// The third word holds sources 38, 39, 46 and 47, which the second leaves out.
namespace {
constexpr std::uint64_t kThird = 1ull << 38 | 1ull << 39 | 1ull << 46 | 1ull << 47;
// The two that are latched or written off: the vertical blank is a pulse, and the lines'
// handler is written off the same way though that source follows its lines.
constexpr std::uint32_t kWrittenOff = 1u << pspirq::vblank | 1u << pspirq::lines;
}  // namespace

std::uint32_t PspInterrupts::pending(unsigned word) const {
    const std::uint64_t all = levels_ | latched_;
    switch (word) {
    case 0: return static_cast<std::uint32_t>(all);
    case 1: return static_cast<std::uint32_t>((all & ~kThird) >> 32);
    default: return static_cast<std::uint32_t>((all >> 38 & 3) | (all >> 46 & 3) << 2);
    }
}

void PspInterrupts::update() {
    const bool level = (pending(0) & mask_[0]) || (pending(1) & mask_[1]) || (pending(2) & mask_[2]);
    if (level == output_)
        return;
    output_ = level;
    if (on_output)
        on_output(level);
}

void PspInterrupts::set(unsigned source, bool level) {
    const std::uint64_t bit = 1ull << (source & 63);
    levels_ = level ? levels_ | bit : levels_ & ~bit;
    update();
}

void PspInterrupts::latch(unsigned source) {
    latched_ |= 1ull << (source & 63);
    update();
}

// 0x00, 0x10, 0x20 are pending, and 0x04, 0x14, 0x24 read the same; 0x08, 0x18, 0x28 enable.
std::uint32_t PspInterrupts::read(Addr offset, unsigned size) {
    words_only(diag_, *this, offset, size);
    const unsigned word = offset / 0x10;
    const unsigned reg = offset % 0x10;
    if (word < 3 && (reg == 0 || reg == 4))
        return pending(word);
    if (word < 3 && reg == 8)
        return mask_[word];
    psp_refuse(diag_, "unknown register", name(), offset, "read");
}

void PspInterrupts::write(Addr offset, unsigned size, std::uint32_t value) {
    words_only(diag_, *this, offset, size);
    const unsigned word = offset / 0x10;
    const unsigned reg = offset % 0x10;
    if (word < 3 && reg == 8) {
        mask_[word] = value;
    } else if (offset == 0 && !(value & ~kWrittenOff)) {
        latched_ &= ~std::uint64_t{value};
    } else {
        psp_refuse(diag_, "unknown register", name(), offset, "write");
    }
    update();
}

void PspInterrupts::reset() {
    levels_ = latched_ = 0;
    mask_ = {};
    update();
}

// ---------------------------------------------------------------- the timers
//
// The control word: bits 0-21 the period, bit 22 the interrupt, bit 23 counting, bits 24-31
// the rounds finished (read), bit 31 start the round and the count of rounds anew (write).
// Reading it clears the rounds, and with them the interrupt; its copy at 0x100 does not.

namespace {
constexpr std::uint32_t kPeriod = 0x3FFFFF, kInterrupt = 1u << 22, kRunning = 1u << 23, kRestart = 1u << 31;
constexpr std::uint64_t kLargestRatio = 1u << 16;
}  // namespace

// Ticks happen kHz * num / den times a second.
void PspTimers::rate(Timer& t, unsigned n) {
    const std::uint32_t shared = std::gcd(t.num, t.den);
    if (!t.num || !t.den || t.num / shared > kLargestRatio || t.den / shared > kLargestRatio)
        psp_refuse(diag_, "unknown value", name(), n * 0x10 + 8, "a prescaler this model does not count with");
    // 1e12 / 48e6 is 1e6 / 48.
    std::uint64_t p = std::uint64_t{t.den / shared} * 1'000'000;
    std::uint64_t q = std::uint64_t{t.num / shared} * (kHz / 1'000'000);
    const std::uint64_t g = std::gcd(p, q);
    t.p = p / g;
    t.q = q / g;
}

void PspTimers::restart(Timer& t) {
    t.base = clock_.now();
    t.counted = 0;
}

void PspTimers::sync(Timer& t) {
    if (!t.running)
        return;
    const std::uint64_t past = clock_.now() - t.base;
    const std::uint64_t ticks = past / t.p * t.q + past % t.p * t.q / t.p;
    std::uint64_t d = ticks - t.counted;
    t.counted = ticks;
    if (d <= t.left) {
        t.left -= static_cast<std::uint32_t>(d);
        return;
    }
    d -= std::uint64_t{t.left} + 1;
    const std::uint64_t round = std::uint64_t{t.period} + 1;
    const std::uint64_t rounds = t.rounds + 1 + d / round;
    t.rounds = rounds > 255 ? 255 : static_cast<std::uint32_t>(rounds);
    t.left = static_cast<std::uint32_t>(t.period - d % round);
}

// The line, and the event that raises it.
void PspTimers::arm(unsigned n) {
    Timer& t = timers_[n];
    if (t.event)
        clock_.cancel(t.event);
    t.event = 0;
    irq_.set(pspirq::timer0 + n, t.interrupt && t.rounds);
    if (!t.running || !t.interrupt || t.rounds)
        return;
    const std::uint64_t tick = t.counted + t.left + 1;
    const Picoseconds when = t.base + tick / t.q * t.p + (tick % t.q * t.p + t.q - 1) / t.q;
    t.event = clock_.at(when, [this, n] {
        timers_[n].event = 0;
        sync(timers_[n]);
        arm(n);
    });
}

std::uint32_t PspTimers::control(const Timer& t) {
    return t.period | (t.interrupt ? kInterrupt : 0) | (t.running ? kRunning : 0) | t.rounds << 24;
}

std::uint32_t PspTimers::read(Addr offset, unsigned size) {
    words_only(diag_, *this, offset, size);
    const unsigned n = (offset & 0xFF) / 0x10;
    const unsigned reg = offset & 0x0F;
    if (n < 4 && offset < 0x40) {
        Timer& t = timers_[n];
        sync(t);
        switch (reg) {
        case 0x0: {
            const std::uint32_t value = control(t);
            if (t.rounds) {  // else the event is right, and a new one would end the core's turn
                t.rounds = 0;
                arm(n);
            }
            return value;
        }
        case 0x4: return t.left;
        case 0x8: return t.num;
        case 0xC: return t.den;
        default: break;
        }
    } else if (n < 4 && offset >= 0x100 && reg == 0) {
        sync(timers_[n]);
        return control(timers_[n]);
    }
    psp_refuse(diag_, "unknown register", name(), offset, "read");
}

void PspTimers::write(Addr offset, unsigned size, std::uint32_t value) {
    words_only(diag_, *this, offset, size);
    const unsigned n = offset / 0x10;
    const unsigned reg = offset & 0x0F;
    if (offset >= 0x40 || (reg != 0 && reg != 8 && reg != 0xC))
        psp_refuse(diag_, "unknown register", name(), offset, "write");
    Timer& t = timers_[n];
    sync(t);
    if (reg == 0) {
        const bool was = t.running;
        t.period = value & kPeriod;
        t.interrupt = value & kInterrupt;
        t.running = value & kRunning;
        if (value & kRestart) {
            t.left = t.period;
            t.rounds = 0;
        } else if (t.left > t.period) {
            t.left = t.period;
        }
        if (t.running && (!was || (value & kRestart))) {
            rate(t, n);
            restart(t);
        }
    } else {
        (reg == 8 ? t.num : t.den) = value;
        // The driver sets it while the timer is stopped; it is looked at when it counts.
        if (t.running) {
            rate(t, n);
            restart(t);
        }
    }
    arm(n);
}

void PspTimers::reset() {
    for (unsigned n = 0; n < 4; n++) {
        if (timers_[n].event)
            clock_.cancel(timers_[n].event);
        timers_[n] = Timer{};
        irq_.set(pspirq::timer0 + n, false);
    }
}

// ---------------------------------------------------------------- the system time
//
// 0x0 the time, 0x4 what it is compared with, 0x8 and 0xC divide and multiply 48 MHz (48 and
// 1: microseconds), 0x10 a mode of which only 0 is known. The interrupt stays until the
// compared value is written.

std::uint64_t PspSystemTime::ticks() const {
    if (!counts())
        return 0;
    const std::uint64_t past = clock_.now() - base_;
    const std::uint64_t p = std::uint64_t{den_} * 1'000'000;
    const std::uint64_t q = std::uint64_t{num_} * (PspTimers::kHz / 1'000'000);
    return past / p * q + past % p * q / p;
}

void PspSystemTime::restart(std::uint32_t value) {
    start_ = value;
    base_ = clock_.now();
}

void PspSystemTime::arm() {
    if (event_)
        clock_.cancel(event_);
    event_ = 0;
    irq_.set(pspirq::system_time, false);
    if (!counts())
        return;
    // The next tick at which the two are equal, after now.
    const std::uint64_t so_far = ticks();
    const std::uint32_t away = compare_ - (start_ + static_cast<std::uint32_t>(so_far));
    const std::uint64_t tick = so_far + (away ? away : std::uint64_t{1} << 32);
    const std::uint64_t p = std::uint64_t{den_} * 1'000'000;
    const std::uint64_t q = std::uint64_t{num_} * (PspTimers::kHz / 1'000'000);
    event_ = clock_.at(base_ + tick / q * p + (tick % q * p + q - 1) / q, [this] {
        event_ = 0;
        irq_.set(pspirq::system_time, true);
    });
}

std::uint32_t PspSystemTime::read(Addr offset, unsigned size) {
    words_only(diag_, *this, offset, size);
    switch (offset) {
    case 0x0: return start_ + static_cast<std::uint32_t>(ticks());
    case 0x4: return compare_;
    case 0x8: return den_;
    case 0xC: return num_;
    default: psp_refuse(diag_, "unknown register", name(), offset, "read");
    }
}

void PspSystemTime::write(Addr offset, unsigned size, std::uint32_t value) {
    words_only(diag_, *this, offset, size);
    const std::uint32_t now = start_ + static_cast<std::uint32_t>(ticks());
    switch (offset) {
    case 0x0: restart(value); break;
    case 0x4: compare_ = value; break;
    case 0x8:
    case 0xC:
        if (value > 0xFFFF)
            psp_refuse(diag_, "unknown value", name(), offset, "a prescaler this model does not count with");
        restart(now);
        (offset == 0x8 ? den_ : num_) = value;
        break;
    case 0x10:
        if (value)
            psp_refuse(diag_, "unknown value", name(), offset, "a mode");
        return;
    default: psp_refuse(diag_, "unknown register", name(), offset, "write");
    }
    arm();
}

void PspSystemTime::reset() {
    if (event_)
        clock_.cancel(event_);
    event_ = 0;
    start_ = compare_ = num_ = den_ = 0;
    base_ = 0;
    irq_.set(pspirq::system_time, false);
}

// ---------------------------------------------------------------- system control

bool PspSysreg::plain(Addr offset) {
    switch (offset) {
    case 0x50:
    case 0x54:
    case 0x58:  // clock gates
    case 0x5C:
    case 0x60:
    case 0x64:  // clock selects
    case 0x74:
    case 0x78:
    case 0x7C:  // power, pins
        return true;
    default: return false;
    }
}

// Of 333 MHz, in the order of the kernel's table: 37, 148, 190.3, 222, 266.4 and 333 MHz.
constexpr std::array<std::pair<std::uint32_t, std::uint32_t>, 6> kPllSettings = {
    {{1, 9}, {4, 9}, {4, 7}, {2, 3}, {4, 5}, {1, 1}}};
constexpr Addr kSemaphore = 0x48, kPll = 0x68;

std::pair<std::uint32_t, std::uint32_t> PspSysreg::pll() const {
    const std::uint32_t setting = words_[kPll / 4];
    const auto [num, den] = kPllSettings[setting & 7];
    return {num, setting & 8 ? 2 * den : den};
}

// The core runs at 333 MHz when it is let go, so that is what the PLL is set to.
void PspSysreg::reset() {
    words_ = {};
    words_[kPll / 4] = 5;
    if (on_pll)
        on_pll();
}

// Made up, like KIRK's key of this console: nobody has one that says so in its fuses.
void PspSysreg::set_serial(ByteSpan console_seed) {
    constexpr std::string_view kLabel("PSP serial number\0", 18);
    const auto digest = hmac_sha256(console_seed, bytes_in(kLabel));
    std::uint64_t serial = 0;
    for (unsigned i = 0; i < 8; i++)
        serial |= std::uint64_t{digest[i]} << (8 * i);
    serial_ = serial;
}

std::uint32_t PspSysreg::read(Addr offset, unsigned size) {
    words_only(diag_, *this, offset, size);
    if (offset == 0x00)
        return 0;  // the causes of an NMI: this machine has none
    if (offset == 0x98)
        return 0;  // fuses: how much the voltages are off, and here there are none
    if (offset == 0x90 || offset == 0x94) {
        if (!serial_) {
            psp_refuse(diag_, "missing serial number", name(), offset,
                       "the serial number, and this machine was not told which console it is");
        }
        return static_cast<std::uint32_t>(offset == 0x90 ? *serial_ : *serial_ >> 32);
    }
    if (offset == 0x40)
        return kVersion | words_[offset / 4];
    if (offset == 0x3C || offset == kSemaphore || offset == 0x4C || offset == kPll || plain(offset))
        return words_[offset / 4];
    psp_refuse(diag_, "unknown register", name(), offset, "read");
}

void PspSysreg::write(Addr offset, unsigned size, std::uint32_t value) {
    words_only(diag_, *this, offset, size);
    if (offset == 0x04) {
        // Ones clear causes of an NMI, and there are none.
    } else if (offset == 0x3C) {
        // Two signals to the timers, which the display driver pulses. Nothing is known to
        // listen, so they are only kept.
        if (value & ~3u)
            psp_refuse(diag_, "unknown value", name(), offset, "a timer event of more than two");
        words_[offset / 4] = value;
    } else if (offset == 0x40) {
        words_[offset / 4] = value & 0x103;  // how much memory there is, as the boot chain sets it
    } else if (offset == kSemaphore) {
        // Between this processor, 1, and the Media Engine's, 2: the first to write has it.
        if (value > 2)
            psp_refuse(diag_, "unknown value", name(), offset, "the semaphore, of a third processor");
        std::uint32_t& owner = words_[offset / 4];
        if (!value || !owner)
            owner = value;
    } else if (offset == kPll) {
        // Bit 7 starts the change, which is over at once.
        if ((value & ~0x8Fu) || (value & 7) >= kPllSettings.size())
            psp_refuse(diag_, "unknown value", name(), offset, "a setting of the PLL that the kernel's table lacks");
        words_[offset / 4] = value & 0xF;
        if (on_pll)
            on_pll();
    } else if (offset == 0x4C) {
        if (value & 1)
            psp_refuse(diag_, "unknown value", name(), offset, "a reset of the whole PSP");
        const bool core = value & 2;
        words_[offset / 4] = value & ~2u;  // the core is reset and the bit falls back
        if (core && on_core_reset)
            on_core_reset();
    } else if (plain(offset)) {
        words_[offset / 4] = value;
    } else {
        psp_refuse(diag_, "unknown register", name(), offset, "write");
    }
}

// ---------------------------------------------------------------- dividers

std::uint32_t PspDividers::read(Addr offset, unsigned size) {
    words_only(diag_, *this, offset, size);
    if (offset == 0)
        return cpu_;
    if (offset == 4)
        return bus_;
    psp_refuse(diag_, "unknown register", name(), offset, "read");
}

void PspDividers::write(Addr offset, unsigned size, std::uint32_t value) {
    words_only(diag_, *this, offset, size);
    if (offset != 0 && offset != 4)
        psp_refuse(diag_, "unknown register", name(), offset, "write");
    const std::uint32_t num = value >> 16;
    const std::uint32_t den = value & 0xFFFF;
    if (!num || num > den || den > 0x1FF)
        psp_refuse(diag_, "unknown value", name(), offset, "not a ratio");
    (offset == 0 ? cpu_ : bus_) = value;
    if (offset == 0 && on_change)
        on_change();
}

void PspDividers::reset() {
    cpu_ = bus_ = 0x01FF01FF;
    if (on_change)
        on_change();
}

// ---------------------------------------------------------------- memory

// 0x04: a write starts the barrier. The words from 0x20 are the controller's set-up. With
// 0x40 the kernel moves the delay of the memory's strobe after a change of the PLL, and looks
// for bit 8 to come and go; it gives up after 350 looks, and here it always has to.
PspMemoryControl::PspMemoryControl()
    : RegisterList("PSP memory controller", {{0x00, Kind::ReadZero},
                                             {0x04, Kind::Starts},
                                             {0x20, Kind::ReadWrite},
                                             {0x24, Kind::ReadWrite},
                                             {0x2C, Kind::ReadWrite},
                                             {0x30, Kind::ReadWrite},
                                             {0x34, Kind::WriteOnly},
                                             {0x38, Kind::ReadWrite},
                                             {0x40, Kind::ReadWrite},
                                             {0x44, Kind::WriteOnly}}) {}

std::uint32_t PspMemoryControl::read(Addr offset, unsigned size) {
    const std::uint32_t value = RegisterList::read(offset, size);
    return offset == 0 ? 0xF : value;  // every port's barrier is through
}

std::shared_ptr<RegisterList> psp_protection() {
    // The firmware stops at 0x48. A custom firmware opens the memory past 64 MiB with ones in all
    // sixteen words from 0x40 on.
    std::map<Addr, RegisterList::Kind> registers;
    for (Addr at = 0; at < 0x80; at += 4)
        registers.emplace(at, RegisterList::Kind::ReadWrite);
    return std::make_shared<RegisterList>("PSP memory protection", std::move(registers));
}

}  // namespace vitaemu
