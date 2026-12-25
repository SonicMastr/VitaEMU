#include "hw/syscon/k0r_adc.h"

#include <stdexcept>
#include <string>

#include "hw/syscon/k0r_timers.h"

namespace vitaemu {
namespace {

constexpr std::uint32_t kAdcr = 0xFFF1E, kAdm = 0xFFF30, kAds = 0xFFF31;
constexpr std::uint16_t kConvert = 0x80, kPowered = 0x01;
constexpr std::uint16_t kEndOfConversion = 0x34;
constexpr std::uint64_t kConversion = 264;  // clocks, whatever ADM's speed bits say (docs/STANDINS.md, row 104)

}  // namespace

K0rAdc::K0rAdc(K0rRegisters& registers, K0rInterruptUnit& interrupts, Scheduler& scheduler)
    : registers_(registers), interrupts_(interrupts), scheduler_(scheduler) {
    levels_.fill(kNothing);
    registers_.add(kAdcr, {.name = "ADCR", .size = 2, .write = [this](std::uint16_t, std::uint16_t) {
                               registers_.unsupported(kAdcr, "it is a result and cannot be written");
                           }});
    registers_.add(kAdm, {.name = "ADM", .write = [this](std::uint16_t value, std::uint16_t old) {
                              if (!(value & kConvert))
                                  scheduler_.cancel(event_);
                              else if (!(value & kPowered))
                                  registers_.unsupported(kAdm, "a conversion with the converter's power off");
                              else if (!(old & kConvert))
                                  start();
                          }});
    registers_.add(kAds, {.name = "ADS", .write = [this](std::uint16_t, std::uint16_t) {
                              if (registers_.value(kAdm) & kConvert)
                                  start();
                          }});
}

void K0rAdc::set_level(unsigned channel, std::uint16_t level) {
    if (channel >= levels_.size() || level > 0x3FF)
        throw std::logic_error("K0rAdc: no such channel or level");
    levels_[channel] = level;
}

void K0rAdc::state(State& s) {
    for (std::uint16_t& level : levels_)
        s.value(level);
    s.event(scheduler_, event_, [this] { finished(); });
}

// Also in the middle of a conversion, which another channel's then takes the place of.
void K0rAdc::start() {
    const std::uint16_t channel = registers_.value(kAds);
    scheduler_.cancel(event_);
    if (channel >= levels_.size() || levels_[channel] == kNothing)
        return registers_.unsupported(kAds, "nothing is connected to channel " + std::to_string(channel) + " of the A/D converter");
    event_ = scheduler_.schedule(kConversion * kK0rClock, [this] { finished(); });
}

void K0rAdc::finished() {
    registers_.set(kAdcr, static_cast<std::uint16_t>(levels_[registers_.value(kAds)] << 6));
    interrupts_.request(kEndOfConversion);
    start();
}

}  // namespace vitaemu
