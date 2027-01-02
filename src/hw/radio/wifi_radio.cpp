#include "hw/radio/wifi_radio.h"

namespace vitaemu {

namespace {
enum Register : std::uint16_t {
    kPower = 0x002,
    kLoaded = 0x019,
    kSteps = 0x047,   // by which the chip's processor leads the 8051 through a calibration
    kEvents = 0x0B2,  // of the 8051; writing a 1 clears
    kStages = 0x0C7,  // of its supply: a switch for each, and behind it an answer
    kStagesUp = 0x0C8,
};
constexpr std::uint8_t kOn = 1u << 1;        // of kPower
constexpr std::uint8_t kWrongSum = 1u << 1;  // of kLoaded
constexpr std::uint8_t kMeasure = 1u << 5;   // of kSteps

constexpr std::uint16_t kProgram = 0x8000;  // where the program goes, for the serial bus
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

void WifiRadio::reset() {
    RadioUnit::reset();
    front_.reset();
    controller_.stop();
    upload_.reset();
}

}  // namespace vitaemu
