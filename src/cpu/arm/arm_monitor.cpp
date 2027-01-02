#include "cpu/arm/arm_monitor.h"

#include <format>
#include <optional>
#include <string>

namespace vitaemu {

namespace {

// PMCR: implementer ARM, this processor, six counters.
constexpr std::uint32_t kIdentity = 0x4109'3000, kEnable = 1, kResetEvents = 2, kResetCycles = 4, kDivide = 8,
                        kKept = 0x39;

// How often an event has happened, or nothing if it is not modelled. A cycle is one of
// ArmCore::clocks. What counts misses, wrong predictions and stalls goes by ArmCaches and stays at zero
// without it; so do the other stalls in any case (docs/STANDINS.md).
std::optional<std::uint64_t> count_of(unsigned event, const ArmCounts& n) {
    switch (event) {
    case 0x00: return 0;  // only by software: see PMSWINC
    case 0x01: return n.code_misses;
    case 0x02: return n.near_code_misses;
    case 0x03: return n.data_misses;
    case 0x05: return n.near_data_misses;
    case 0x10: return n.mispredicted;
    case 0x50: return n.asked_others - n.others_had;
    case 0x51: return n.others_had;
    case 0x60: return n.code_waits;
    case 0x61: return n.load_waits;
    case 0x62: return n.table_walks * 5;
    case 0x63: return n.exclusive_done;
    case 0x64: return n.exclusive_failed;
    case 0x65: return n.evictions;
    case 0x81: return n.store_waits;
    case 0x85: return n.near_data_misses * 4 + n.table_walks * 3;
    case 0x04: return n.doublewords;  // the data cache is looked at
    case 0x06: return n.loads;
    case 0x07: return n.stores;
    case 0x09: return n.exceptions;
    case 0x0A: return n.returns;
    case 0x0B: return n.contexts;
    case 0x0C: return n.jumps + n.isb;
    case 0x0D: return n.immediate_branches + n.isb;
    case 0x0F: return n.misaligned;
    case 0x11: return n.clocks;
    case 0x12: return n.of.branches;
    case 0x68: return n.of.instructions;
    case 0x6E: return n.function_returns;
    case 0x70: return n.of.main;
    case 0x71: return n.of.second;
    case 0x72: return n.of.memory;
    case 0x73: return n.of.floats;
    case 0x74: return n.of.vectors;
    case 0x90: return n.isb;
    case 0x91: return n.dsb;
    case 0x92: return n.dmb;
    case 0x93: return n.interrupts;
    case 0xA0: return n.preload_asked;
    case 0xA1: return n.preload_skipped;
    case 0xA2: return n.preload_flushed;
    case 0xA3: return n.preload_done;
    case 0xA4: return n.preload_refused;
    case 0xA5: return n.preload_programmed;
    case 0x40:
    case 0x41:
    case 0x42:  // Java byte codes
    case 0x66:
    case 0x67:
    case 0x80:
    case 0x82:
    case 0x83:
    case 0x84:
    case 0x86:  // stalls
    case 0x8A:
    case 0x8B: return 0;  // clocks switched off
    default: return std::nullopt;
    }
}

bool from_code(unsigned event) {
    switch (event) {
    case 0x04:
    case 0x06:
    case 0x07:
    case 0x0C:
    case 0x0D:
    case 0x0F:
    case 0x12:
    case 0x63:
    case 0x64:
    case 0x68:
    case 0x6E:
    case 0x70:
    case 0x71:
    case 0x72:
    case 0x73:
    case 0x74:
    case 0x90:
    case 0x91:
    case 0x92: return true;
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
    for (unsigned n = 0; n < kEvents; n++) {
        if ((enabled_ >> n & 1) && !count_of(counters_[n].event, {})) {
            throw Refused(std::format("the performance monitor is to count event 0x{:02x}, which is not modelled",
                                      counters_[n].event));
        }
    }
}

ArmMonitor::Counter& ArmMonitor::selected() {
    if (select_ >= kEvents)
        throw Refused("the performance monitor has no counter " + std::to_string(select_));
    return counters_[select_];
}

bool ArmMonitor::needs_code() const {
    if (control_ & kEnable) {
        for (unsigned n = 0; n < kEvents; n++) {
            if ((enabled_ >> n & 1) && from_code(counters_[n].event))
                return true;
        }
    }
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
        if (value & kResetEvents) {
            for (Counter& c : counters_)
                c.value = 0;
        }
        if (value & kResetCycles) {
            cycles_.value = 0;
            part_ = 0;
        }
        break;
    case 0xC1: enabled_ |= value & kAll; break;
    case 0xC2: enabled_ &= ~value; break;
    case 0xC3: overflow_ &= ~value; break;
    case 0xC4:
        for (unsigned n = 0; n < kEvents; n++) {
            if ((value >> n & 1) && counters_[n].event == 0 && (control_ & kEnable) && (enabled_ >> n & 1) &&
                ++counters_[n].value == 0)
                overflow_ |= 1u << n;
        }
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
