// What the console's power chips measure: the battery, and what feeds the console. The
// default is a healthy battery, four fifths full, running the console, and it stays that way.
// BatteryCell is one that empties and charges. docs/hardware/board-power.md.
#pragma once

#include <cstdint>
#include <optional>

#include "core/state.h"

namespace vitaemu {

struct Battery {
    unsigned percent = 80;          // state of charge
    unsigned health = 100;          // percent of the capacity it had when new
    unsigned full_mah = 2210;       // what it holds when full
    unsigned millivolts = 3950;
    int milliamps = -250;           // into the battery; negative: it is being drained
    int temperature = 250;          // tenths of a degree Celsius
    unsigned cycles = 30;           // full charges so far
    bool charger = false;           // the charger is plugged in
    bool usb = false;               // a PC's USB cable brings 5 V
    std::optional<unsigned> left_mah{};  // what is in it; else as `percent` says
    bool operator==(const Battery&) const = default;
};
void state(State& s, Battery& battery);

// What the charger may do, as the syscon has set it.
struct ChargeLimits {
    bool battery = true;         // the battery may be charged at all
    bool charger = true;         // from the charger
    bool usb = true;             // from the USB cable
    unsigned charge_ma = 500;    // into the battery
    unsigned charger_ma = 1200;  // out of the charger
    unsigned usb_ma = 100;       // out of the USB cable
};

// The battery over time. It goes in whole seconds, as the gauge measures, and in whole
// numbers, so a run comes out the same twice.
class BatteryCell {
public:
    // Half a percent more than `percent`, so that it still says so for a while; 0 and 100 are exact.
    // std::invalid_argument for more than 100.
    explicit BatteryCell(unsigned percent);

    void set_percent(unsigned percent);  // the same; the current is measured with the next second
    void set_supply(bool charger, bool usb);
    // One second, in which the console takes `load_ma`.
    void second(unsigned load_ma, const ChargeLimits& limits);

    const Battery& reading() const { return reading_; }
    void state(State& s);

private:
    void measure(int milliamps);

    std::uint64_t charge_ = 0;  // mA x s
    Battery reading_;
};

}  // namespace vitaemu
