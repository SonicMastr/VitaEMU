#include "hw/board/battery.h"

#include <algorithm>
#include <iterator>
#include <stdexcept>

namespace vitaemu {
namespace {

// The voltage at rest by the state of charge: a lithium-ion cell's usual curve, in our own round
// numbers, a straight line between two of them. docs/STANDINS.md 281.
constexpr struct {
    int percent, millivolts;
} kAtRest[] = {{0, 3300}, {2, 3480}, {5, 3600}, {10, 3680}, {20, 3740}, {40, 3800}, {60, 3880}, {80, 3990}, {90, 4080}, {100, 4185}};
constexpr int kResistance = 160;    // mOhm
constexpr int kFullVoltage = 4200;  // the charger goes no higher, so the current falls towards the end
constexpr int kRoom = 250;          // tenths of a degree
constexpr int kWarming = 20;        // mA of charging for a tenth of a degree more

std::uint64_t capacity(const Battery& b) { return std::uint64_t{b.full_mah} * 3600; }

// `share` in tenths of a percent.
int at_rest(int share) {
    for (std::size_t n = 1; n < std::size(kAtRest); n++) {
        const auto &low = kAtRest[n - 1], &high = kAtRest[n];
        if (share <= high.percent * 10)
            return low.millivolts + (high.millivolts - low.millivolts) * (share - low.percent * 10) / ((high.percent - low.percent) * 10);
    }
    return std::end(kAtRest)[-1].millivolts;
}

}  // namespace

BatteryCell::BatteryCell(unsigned percent) { set_percent(percent); }

void BatteryCell::set_percent(unsigned percent) {
    if (percent > 100)
        throw std::invalid_argument("a battery is 0 to 100 percent full");
    const std::uint64_t tenths = percent == 0 || percent == 100 ? percent * 10 : percent * 10 + 5;
    charge_ = capacity(reading_) * tenths / 1000;
    measure(reading_.milliamps);
}

void BatteryCell::set_supply(bool charger, bool usb) {
    reading_.charger = charger;
    reading_.usb = usb;
}

void BatteryCell::second(unsigned load_ma, const ChargeLimits& limits) {
    // The charger goes first; both at once do not add up.
    const bool from_charger = reading_.charger && limits.charger, from_usb = reading_.usb && limits.usb;
    const int supply = static_cast<int>(from_charger ? limits.charger_ma : from_usb ? limits.usb_ma : 0);
    int current = supply - static_cast<int>(load_ma);
    if (current > 0) {
        const int rest = at_rest(static_cast<int>(charge_ * 1000 / capacity(reading_)));
        current = std::min({current, static_cast<int>(limits.charge_ma), (kFullVoltage - rest) * 1000 / kResistance});
        if (!limits.battery || charge_ == capacity(reading_))
            current = 0;
    }
    if (current >= 0)
        charge_ = std::min(charge_ + static_cast<std::uint64_t>(current), capacity(reading_));
    else
        charge_ -= std::min(charge_, static_cast<std::uint64_t>(-current));
    // The warmth follows by a tenth of a degree a second.
    const int warm = kRoom + std::max(current, 0) / kWarming;
    reading_.temperature += (warm > reading_.temperature) - (warm < reading_.temperature);
    measure(current);
}

void BatteryCell::measure(int milliamps) {
    reading_.milliamps = milliamps;
    reading_.percent = static_cast<unsigned>(charge_ * 100 / capacity(reading_));
    reading_.left_mah = static_cast<unsigned>(charge_ / 3600);
    const int volts = at_rest(static_cast<int>(charge_ * 1000 / capacity(reading_))) + milliamps * kResistance / 1000;
    reading_.millivolts = static_cast<unsigned>(std::min(volts, kFullVoltage));
}

void state(State& s, Battery& b) {
    s.value(b.percent);
    s.value(b.health);
    s.value(b.full_mah);
    s.value(b.millivolts);
    s.value(b.milliamps);
    s.value(b.temperature);
    s.value(b.cycles);
    s.value(b.charger);
    s.value(b.usb);
    s.value(b.left_mah);
}

void BatteryCell::state(State& s) {
    s.value(charge_);
    vitaemu::state(s, reading_);
}

}  // namespace vitaemu
