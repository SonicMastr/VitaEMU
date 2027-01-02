#include "hw/radio/bluetooth_link.h"

#include <algorithm>

namespace vitaemu {

namespace {
enum Register : Addr {
    kState = 0x020,  // what it does with the air, in bits 0 to 3
    kEvents = 0x030,
    kTimersEnabled = 0x120,  // a bit for each
    kTimersDue = 0x160,
    kInterrupts = 0x17E,   // which of its parts want something; its timers have no bit here
    kLinks = 0x800,        // 0x20 for each
    kTimerCounts = 0x880,  // in slots
    kRadio = 0xC40,        // a way to the registers of the Bluetooth radio, and its eight bytes
    kRadioBytes = 0xC44,
    kVoice = 0xE7E,
};
constexpr Addr kTimerCountsEnd = kTimerCounts + 2 * 2, kLinksEnd = kTimerCounts, kPerLink = 0x20;
// Of what each link has: its clock in pairs of slots, and where in a slot that goes on
enum LinkRegister : Addr { kClockLow = 0x08, kClockHigh = 0x0A, kPhase = 0x1E };
constexpr auto kLinkSettings = std::to_array<Addr>({0x00, 0x02, 0x04, 0x0E});

// Of kRadio: which register is the first, in bits 0 to 8, and how many less one, in bits 11 to 13
constexpr std::uint16_t kRadioAt = 0x1FF, kRadioDone = 1u << 10, kRadioStart = 1u << 14, kRadioReads = 1u << 15;
constexpr unsigned kRadioMore = 11;

constexpr Picoseconds kSlot = 625'000'000;
constexpr std::uint32_t kClockMask = (1u << 26) - 1;

// The settings that the program uses: the first and the last of several in a row
struct Row {
    Addr first = 0, last = 0;
};
constexpr auto kSettings = std::to_array<Row>(
    {{0x002, 0x006}, {0x010, 0x016}, {0x038, 0x038}, {0x100, 0x112}, {0x11C, 0x11E}, {0x122, 0x122}, {0x126, 0x136},
     {0x13A, 0x13A}, {0x1F0, 0x1F4}, {0x28A, 0x28A}, {0x400, 0x408}, {0x448, 0x448}, {0x44E, 0x44E}, {0x8A0, 0x8A0},
     {0x8BC, 0x8CC}, {0x8E0, 0x8E0}, {0x8F2, 0x8F8}, {0x906, 0x906}, {0x90C, 0x90C}, {0x910, 0x916}, {0x91E, 0x920},
     {0xA02, 0xA02}, {0xA08, 0xA0A}, {0xA1A, 0xA1A}, {0xA1E, 0xA26}, {0xA32, 0xA32}, {0xA6E, 0xA70}, {0xAAC, 0xAB0},
     {0xAB4, 0xAB4}, {0xAB8, 0xAB8}, {0xABC, 0xABC}, {0xC00, 0xC80}, {0xD00, 0xD00}, {0xD80, 0xD84}, {0xD92, 0xD94},
     {0xDA0, 0xDA0}, {0xDAA, 0xDAA}, {0xDB6, 0xDB6}, {0xE00, 0xE00}, {0xE20, 0xE20}, {0xE40, 0xE40}, {0xE60, 0xE60},
     {0xE64, 0xE64}, {0xE80, 0xE80}, {0xE90, 0xE90}, {0xEA0, 0xEA0}, {0xEB0, 0xEB0}, {0xEC0, 0xEC0}, {0xED0, 0xED0}});

bool is_link(Addr at) { return at >= kLinks && at < kLinksEnd; }
bool is_setting(Addr at) {
    if (is_link(at))
        return std::ranges::binary_search(kLinkSettings, at % kPerLink);
    return at % 2 == 0 &&
           std::ranges::any_of(kSettings, [at](const Row& row) { return at >= row.first && at <= row.last; });
}
bool is_timer(Addr at) { return at >= kTimerCounts && at < kTimerCountsEnd; }
}  // namespace

std::uint64_t BluetoothLink::slots() const { return (wires_.now() - began_) / kSlot; }

std::uint32_t BluetoothLink::clock(unsigned link) const {
    return static_cast<std::uint32_t>(slots() / 2 + ahead_[link]) & kClockMask;
}

std::uint16_t BluetoothLink::left(unsigned n) const {
    const std::uint64_t now = slots();
    return static_cast<std::uint16_t>(std::max(timers_[n].ends, now) - now);
}

std::uint16_t BluetoothLink::due() const {
    std::uint16_t out = 0;
    for (unsigned n = 0; n < kTimers; n++) {
        if (!left(n))
            out |= 1u << n;
    }
    return out & kept(kTimersEnabled);
}

void BluetoothLink::line() const { wires_.irq(static_cast<unsigned>(RadioLine::BluetoothLink), due() != 0); }

void BluetoothLink::begin(unsigned n, std::uint16_t count) {
    Timer& timer = timers_[n];
    wires_.scheduler.cancel(timer.event);
    timer.ends = slots() + count;
    timer.event = 0;
    if (count) {
        timer.event = wires_.later(began_ + timer.ends * kSlot - wires_.now(), [this, n] {
            timers_[n].event = 0;
            line();
        });
    }
    line();
}

// It is over at once: what it takes is not known.
void BluetoothLink::reach_radio(std::uint16_t how) {
    const unsigned count = (how >> kRadioMore & 7) + 1;
    for (unsigned n = 0; n < count; n++) {
        std::uint16_t& pair = kept(kRadioBytes + n);
        const unsigned shift = 8 * (n % 2);
        const auto at = static_cast<std::uint16_t>((how & kRadioAt) + n);
        if (how & kRadioReads) {
            pair = static_cast<std::uint16_t>((pair & ~(0xFF << shift)) | radio_.read(at) << shift);
        } else {
            radio_.write(at, static_cast<std::uint8_t>(pair >> shift));
        }
    }
    kept(kRadio) = (how & ~kRadioStart) | kRadioDone;
}

std::uint16_t BluetoothLink::half(Addr at) const {
    if (is_timer(at))
        return left((at - kTimerCounts) / 2);
    if (is_link(at)) {
        switch (at % kPerLink) {
        case kClockLow: return static_cast<std::uint16_t>(clock((at - kLinks) / kPerLink));
        case kClockHigh: return static_cast<std::uint16_t>(clock((at - kLinks) / kPerLink) >> 16);
        case kPhase: return 0;  // they all go on together
        default: break;
        }
    }
    switch (at) {
    case kState:
    case kState + 2:
    case kEvents:
    case kInterrupts:
    case kVoice: return 0;  // nothing goes on
    case kTimersDue: return due();
    default: break;
    }
    if (at != kTimersEnabled && !is_setting(at))
        throw UnmappedOffset(name(), at);
    return kept(at);
}

void BluetoothLink::set_half(Addr at, std::uint16_t value) {
    if (is_timer(at)) {
        begin((at - kTimerCounts) / 2, value);
        return;
    }
    const unsigned link = is_link(at) ? (at - kLinks) / kPerLink : 0;
    if (link && (at % kPerLink == kClockLow || at % kPerLink == kClockHigh)) {  // the first is the chip's own
        const std::uint32_t now = clock(link);
        const std::uint32_t half_word = value;
        ahead_[link] +=
            (at % kPerLink == kClockLow ? (now & ~0xFFFFu) | half_word : (now & 0xFFFF) | half_word << 16) - now;
        return;
    }
    if (at == kEvents)
        return;  // it takes back what it has read there
    if (at != kTimersEnabled && !is_setting(at))
        throw UnmappedOffset(name(), at);
    kept(at) = value;
    if (at == kRadio && value & kRadioStart)
        reach_radio(value);
    if (at != kTimersEnabled)
        return;
    if (value >> kTimers)
        wires_.diag.stop("radio chip", "a timer of a Bluetooth connection");
    line();
}

std::uint32_t BluetoothLink::read(Addr offset, unsigned size) {
    if (size == 4)
        return half(offset) | std::uint32_t{half(offset + 2)} << 16;
    return size == 2 ? half(offset) : half(offset & ~Addr{1}) >> 8 * (offset & 1) & 0xFF;
}

void BluetoothLink::write(Addr offset, unsigned size, std::uint32_t value) {
    if (size == 1) {
        const Addr at = offset & ~Addr{1};
        const unsigned shift = 8 * (offset & 1);
        set_half(at, static_cast<std::uint16_t>((half(at) & ~(0xFFu << shift)) | (value & 0xFF) << shift));
        return;
    }
    set_half(offset, static_cast<std::uint16_t>(value));
    if (size == 4)
        set_half(offset + 2, static_cast<std::uint16_t>(value >> 16));
}

void BluetoothLink::reset() {
    for (Timer& timer : timers_) {
        wires_.scheduler.cancel(timer.event);
        timer = {};
    }
    registers_ = {};
    ahead_ = {};
    began_ = wires_.now();
    line();
}

}  // namespace vitaemu
