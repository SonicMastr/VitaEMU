#include "hw/syscon/k0r_timers.h"

namespace vitaemu {
namespace {

constexpr std::uint32_t kTs[2] = {0xF01B2, 0xF01DA}, kTt0 = 0xF01B4, kRtcc0 = 0xFFF9D, kRtcc1 = 0xFFF9E;
constexpr std::uint16_t kSecondDivider = 0x8000, kOneCount = 0x0008;
constexpr Picoseconds kHalfSecond = 500'000'000'000;

}  // namespace

K0rTimers::K0rTimers(K0rRegisters& registers, K0rInterruptUnit& interrupts, Scheduler& scheduler, Diagnostics&)
    : registers_(registers),
      interrupts_(interrupts),
      scheduler_(scheduler),
      channels_{{0, 0xF01C0, 0xF01C8, 0xFFF70, 0xF01DE, 0x56},
                {1, 0xF0182, 0xF0192, 0xFFF1A, 0xF01B6, 0x2E},
                {2, 0xF0184, 0xF0194, 0xFFF64, 0xF01B6, 0x30},
                {3, 0xF0186, 0xF0196, 0xFFF66, 0xF01B6, 0x32},
                {4, 0xF0188, 0xF0198, 0xFFF68, 0xF01B6, 0x42}} {
    static constexpr const char* kNames[kChannels][3] = {{"TCR10", "TMR10", "TDR10"},
                                                         {"TCR01", "TMR01", "TDR01"},
                                                         {"TCR02", "TMR02", "TDR02"},
                                                         {"TCR03", "TMR03", "TDR03"},
                                                         {"TCR04", "TMR04", "TDR04"}};
    for (unsigned i = 0; i < kChannels; ++i) {
        Channel& c = channels_[i];
        registers_.add(c.tcr, {.name = kNames[i][0], .size = 2, .reset = 0xFFFF, .read = [this, &c] {
                                   if (!c.event)
                                       return registers_.value(c.tcr);
                                   return static_cast<std::uint16_t>((c.due - scheduler_.now() - 1) / c.count);
                               }});
        registers_.add(c.tmr, {.name = kNames[i][1], .size = 2});
        registers_.add(c.tdr, {.name = kNames[i][2], .size = 2});
    }
    registers_.add(0xF01B6, {.name = "TPS0", .size = 2});
    registers_.add(0xF01DE, {.name = "TPS1", .size = 2});
    const auto zero = [] { return std::uint16_t{0}; };
    for (unsigned unit = 0; unit < 2; ++unit)
        registers_.add(kTs[unit], {.name = unit ? "TS1" : "TS0", .size = 2, .read = zero, .write = [this, unit](std::uint16_t bits, std::uint16_t) {
                                       for_each(kTs[unit], unit, bits, &K0rTimers::start);
                                   }});
    registers_.add(kTt0, {.name = "TT0", .size = 2, .read = zero, .write = [this](std::uint16_t bits, std::uint16_t) {
                              for_each(kTt0, 0, bits, &K0rTimers::stop);
                          }});
}

K0rTimers::Channel* K0rTimers::channel(unsigned unit, unsigned number) {
    if (unit)
        return number ? nullptr : &channels_[0];
    return number && number < kChannels ? &channels_[number] : nullptr;
}

void K0rTimers::for_each(std::uint32_t address, unsigned unit, std::uint16_t bits, void (K0rTimers::*what)(Channel&)) {
    for (unsigned n = 0; n < 16; ++n) {
        if (!(bits >> n & 1))
            continue;
        if (Channel* c = channel(unit, n))
            (this->*what)(*c);
        else
            registers_.unsupported(address, "channel " + std::to_string(n) + " is not modelled");
    }
}

void K0rTimers::start(Channel& c) {
    stop(c);
    if (registers_.value(c.tmr) & ~(kSecondDivider | kOneCount))
        return registers_.unsupported(c.tmr, "only a repeating timer and one that counts once are modelled");
    load(c);
}

void K0rTimers::load(Channel& c) {
    const std::uint16_t tmr = registers_.value(c.tmr), tps = registers_.value(c.tps);
    c.count = kK0rClock << (tmr & kSecondDivider ? tps >> 4 & 15 : tps & 15);
    const Picoseconds period = (registers_.value(c.tdr) + 1u) * c.count;
    c.due = scheduler_.now() + period;
    c.event = scheduler_.schedule(period, [this, &c] { over(c); });
}

void K0rTimers::over(Channel& c) {
    c.event = 0;
    if (registers_.value(c.tmr) & kOneCount)
        registers_.set(c.tcr, 0xFFFF);
    else
        load(c);
    interrupts_.request(c.vector);
}

void K0rTimers::state(State& s) {
    for (Channel& c : channels_) {
        s.event(scheduler_, c.event, [this, &c] { over(c); });
        s.value(c.due);
        s.value(c.count);
        if (c.event && !c.count)
            throw FormatError("a kept state has a timer that cannot be");
    }
}

void K0rTimers::stop(Channel& c) {
    if (!c.event)
        return;
    registers_.set(c.tcr, static_cast<std::uint16_t>((c.due - scheduler_.now() - 1) / c.count));
    scheduler_.cancel(c.event);
    c.event = 0;
}

K0rRtc::K0rRtc(K0rRegisters& registers, K0rInterruptUnit& interrupts, Scheduler& scheduler, Diagnostics&)
    : interrupts_(interrupts), scheduler_(scheduler) {
    static constexpr const char* kCounters[] = {"SEC", "MIN", "HOUR", "WEEK", "DAY", "MONTH", "YEAR"};
    for (unsigned i = 0; i < 7; ++i)
        registers.add(0xFFF92 + i, {.name = kCounters[i], .readable = false});
    static constexpr const char* kStored[] = {"SUBCUD", "ALARMWM", "ALARMWH", "ALARMWW"};
    for (unsigned i = 0; i < 4; ++i)
        registers.add(0xFFF99 + i, {.name = kStored[i]});
    registers.add(kRtcc0, {.name = "RTCC0", .write = [this, &registers](std::uint16_t value, std::uint16_t) {
                               if (!(value & 0x80)) {
                                   scheduler_.cancel(event_);
                                   event_ = 0;
                               } else if ((value & 7) != 1) {
                                   registers.unsupported(kRtcc0, "only an interrupt every half second is modelled");
                               } else if (!event_) {
                                   event_ = scheduler_.schedule(kHalfSecond, [this] { tick(); });
                               }
                           }});
    // Bit 0 asks the counters to wait, and bit 1 says that they do.
    registers.add(kRtcc1, {.name = "RTCC1", .read = [&registers] {
                               const std::uint16_t v = registers.value(kRtcc1);
                               return static_cast<std::uint16_t>((v & ~2) | (v & 1) << 1);
                           }});
}

void K0rRtc::state(State& s) {
    s.event(scheduler_, event_, [this] { tick(); });
}

void K0rRtc::tick() {
    event_ = scheduler_.schedule(kHalfSecond, [this] { tick(); });
    interrupts_.request(0x36);
}

}  // namespace vitaemu
