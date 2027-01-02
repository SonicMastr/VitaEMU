#include "hw/radio/wifi_radio.h"

namespace vitaemu {

namespace {
enum Register : std::uint16_t {
    kPower = 0x002,
    kLoaded = 0x019,
    kRatio = 0x029,   // five of them: how much faster than the crystal it swings, a whole number and a fraction
    kSteps = 0x047,   // by which the chip's processor leads the 8051 through a calibration
    kEvents = 0x0B2,  // of the 8051; writing a 1 clears
    kStages = 0x0C7,  // of its supply: a switch for each, and behind it an answer
    kStagesUp = 0x0C8,
};
constexpr std::uint8_t kOn = 1u << 1;        // of kPower
constexpr std::uint8_t kWrongSum = 1u << 1;  // of kLoaded
constexpr std::uint8_t kMeasure = 1u << 5;   // of kSteps

constexpr std::uint16_t kProgram = 0x8000;  // where the program goes, for the serial bus

constexpr unsigned kFractionBits = 21;  // and one for its sign
constexpr unsigned kHalfStep = 39;      // what 1 more in the whole number makes, in units of 0.5 MHz: 3/4 of 26 MHz
}  // namespace

WifiRadio::WifiRadio(RadioWires& wires)
    : RadioUnit("the Wi-Fi radio", wires.diag),
      front_(registers(), [this](bool active) { controller_.set_interrupt(active); }),
      controller_(wires, front_) {}

std::uint8_t WifiRadio::read(std::uint16_t at) {
    controller_.catch_up();
    if (at == kStagesUp)
        return registers()[kStages] >> 1 & 3;
    return at < kRegisters ? front_.radio_register(at) : RadioUnit::read(at);
}

void WifiRadio::write(std::uint16_t at, std::uint8_t value) {
    controller_.catch_up();
    if (at == kEvents) {
        registers()[kEvents] &= static_cast<std::uint8_t>(~value);
        return;
    }
    const std::uint8_t before = RadioUnit::read(at);
    RadioUnit::write(at, value);
    if (at == kPower && before & ~value & kOn)
        front_.ask(WifiFrontEnd::Cause::PowerOff);
    if (at == kSteps && value & ~before & kMeasure)
        front_.ask(WifiFrontEnd::Cause::Measure);
}

void WifiRadio::load(std::uint16_t at, std::uint16_t value) {
    if (at < kProgram) {
        RadioUnit::load(at, value);
        return;
    }
    controller_.stop();
    const RadioUpload::State state = upload_.take(at - kProgram, value, controller_.program());
    if (state == RadioUpload::State::Comes)
        return;
    registers()[kLoaded] = state == RadioUpload::State::Wrong ? kWrongSum : 0;
    front_.reset();
    controller_.start();
}

unsigned WifiRadio::megahertz() {
    const auto at = registers().subspan<kRatio, 5>();
    const int whole = at[0] | (at[1] >> 7) << 8;
    int fraction = (at[2] & 0x3F) << 16 | at[3] << 8 | at[4];
    if (fraction >> kFractionBits)
        fraction -= 2 << kFractionBits;
    const std::int64_t ratio = (std::int64_t{whole} << kFractionBits) + fraction;
    const std::int64_t one = std::int64_t{2} << kFractionBits;
    return static_cast<unsigned>((ratio * kHalfStep + one / 2) / one);
}

void WifiRadio::reset() {
    RadioUnit::reset();
    front_.reset();
    controller_.stop();
    upload_.reset();
}

}  // namespace vitaemu
