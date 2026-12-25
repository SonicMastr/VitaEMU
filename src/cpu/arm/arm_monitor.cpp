#include "cpu/arm/arm_monitor.h"

#include <cstdio>
#include <optional>
#include <string>

namespace vitaemu {

namespace {

// PMCR: implementer ARM, this processor, six counters.
constexpr std::uint32_t kIdentity = 0x4109'3000, kEnable = 1, kResetEvents = 2, kResetCycles = 4, kDivide = 8, kKept = 0x39;

// How often an event has happened, or nothing if it is not modelled. A cycle is one of
// ArmCore::clocks. There are no caches, no lookaside buffers, no branch prediction and no waiting: what
// counts their misses and stalls stays at zero (docs/STANDINS.md).
std::optional<std::uint64_t> count_of(unsigned event, const ArmCounts& n) {
    switch (event) {
    case 0x00: return 0;  // only by software: see PMSWINC
    case 0x04: return n.accesses;  // the data cache is looked at
    case 0x06: return n.loads;
    case 0x07: return n.stores;
    case 0x09: return n.exceptions;
    case 0x0A: return n.returns;
    case 0x0B: return n.contexts;
    case 0x0C: return n.jumps;
    case 0x0D: return n.immediate_branches;
    case 0x11: return n.clocks;
    case 0x12: return n.branches;
    case 0x68: return n.instructions;
    case 0x72: return n.accesses;  // instructions for the load and store unit
    case 0x90: return n.isb;
    case 0x91: return n.dsb;
    case 0x92: return n.dmb;
    case 0x93: return n.interrupts;
    case 0x01: case 0x02: case 0x03: case 0x05: case 0x10:  // misses, wrong predictions
    case 0x40: case 0x41: case 0x42:                        // Java byte codes
    case 0x50: case 0x51:                                   // misses that other cores answer
    case 0x60: case 0x61: case 0x62: case 0x63: case 0x64: case 0x65: case 0x66: case 0x67:  // stalls, and strex below
    case 0x80: case 0x81: case 0x82: case 0x83: case 0x84: case 0x85: case 0x86:             // stalls
    case 0x8A: case 0x8B:                                   // clocks switched off
    case 0xA0: case 0xA1: case 0xA2: case 0xA3: case 0xA4: case 0xA5:                        // the preload engine
        if (event == 0x63 || event == 0x64)  // strex that stored, and that did not
            return std::nullopt;
        return 0;
    default: return std::nullopt;
    }
}

bool from_code(unsigned event) {
    switch (event) {
    case 0x04: case 0x06: case 0x07: case 0x0C: case 0x0D: case 0x12: case 0x72: case 0x90: case 0x91: case 0x92: return true;
    default: return false;
    }
}

}  // namespace

// Brings every counter that runs up to now.
void ArmMonitor::settle(const ArmCounts& now) {
    const auto add = [&](Counter& c, unsigned bit, std::uint64_t total) {
        std::uint64_t more = total - c.at;
        c.at = total;
        if (!(control_ & kEnable) || !(enabled_ >> bit & 1))
            return;
        if (bit == kCycles && (control_ & kDivide)) {
            more += part_;
            part_ = more % 64;
            more /= 64;
        }
        const std::uint64_t sum = c.value + more;
        c.value = static_cast<std::uint32_t>(sum);
        if (sum >> 32)
            overflow_ |= 1u << bit;
    };
    for (unsigned n = 0; n < kEvents; n++)
        add(counters_[n], n, count_of(counters_[n].event, now).value_or(0));
    add(cycles_, kCycles, now.clocks);
}

// Nothing may run that counts something else than it says.
void ArmMonitor::check() const {
    if (!(control_ & kEnable))
        return;
    for (unsigned n = 0; n < kEvents; n++)
        if ((enabled_ >> n & 1) && !count_of(counters_[n].event, {})) {
            char text[80];
            std::snprintf(text, sizeof text, "the performance monitor is to count event 0x%02x, which is not modelled", counters_[n].event);
            throw Refused(text);
        }
}

ArmMonitor::Counter& ArmMonitor::selected() {
    if (select_ >= kEvents)
        throw Refused("the performance monitor has no counter " + std::to_string(select_));
    return counters_[select_];
}

bool ArmMonitor::needs_code() const {
    if (control_ & kEnable)
        for (unsigned n = 0; n < kEvents; n++)
            if ((enabled_ >> n & 1) && from_code(counters_[n].event))
                return true;
    return false;
}

std::uint32_t ArmMonitor::read(unsigned which, const ArmCounts& now) {
    settle(now);
    switch (which) {
    case 0xC0: return kIdentity | control_;
    case 0xC1:
    case 0xC2: return enabled_;
    case 0xC3: return overflow_;
    case 0xC5: return select_;
    case 0xD0: return cycles_.value;
    case 0xD1: return selected().event;
    case 0xD2: return selected().value;
    case 0xE0: return user_;
    case 0xE1:
    case 0xE2: return 0;  // no overflow asks for an interrupt: see write
    default: throw std::logic_error("ArmMonitor: no such register to read");
    }
}

void ArmMonitor::write(unsigned which, std::uint32_t value, const ArmCounts& now) {
    settle(now);
    switch (which) {
    case 0xC0:
        control_ = value & kKept;
        if (value & kResetEvents)
            for (Counter& c : counters_)
                c.value = 0;
        if (value & kResetCycles) {
            cycles_.value = 0;
            part_ = 0;
        }
        break;
    case 0xC1: enabled_ |= value & kAll; break;
    case 0xC2: enabled_ &= ~value; break;
    case 0xC3: overflow_ &= ~value; break;
    case 0xC4:
        for (unsigned n = 0; n < kEvents; n++)
            if ((value >> n & 1) && counters_[n].event == 0 && (control_ & kEnable) && (enabled_ >> n & 1) && ++counters_[n].value == 0)
                overflow_ |= 1u << n;
        break;
    case 0xC5: select_ = value & 0x1F; break;
    case 0xD0:
        cycles_.value = value;
        part_ = 0;
        break;
    case 0xD1: {
        Counter& c = selected();
        c.event = static_cast<std::uint8_t>(value);
        c.at = count_of(c.event, now).value_or(0);
        break;
    }
    case 0xD2: selected().value = value; break;
    case 0xE0: user_ = value & 1; break;
    case 0xE1:
        // Which interrupt of the console it would be is not known, and no module asks for it by itself.
        if (value & kAll)
            throw Refused("an overflow of the performance monitor is to ask for an interrupt, which is not modelled");
        break;
    case 0xE2: break;
    default: throw std::logic_error("ArmMonitor: no such register to write");
    }
    check();
}

}  // namespace vitaemu
