#include "hw/radio/bluetooth_radio.h"

#include <algorithm>
#include <array>

namespace vitaemu {

namespace {
enum Register : std::uint16_t {
    kPower = 0x002,
    kLoaded = 0x046,
    kMemories = 0x16F,  // a switch for each of four, and whether it is ready
    kMemoriesReady = 0x170,
};
constexpr std::uint8_t kOn = 1u << 1, kHeld = 1u << 0;  // of kPower
constexpr std::uint8_t kProgramLoaded = 1u << 5, kTableLoaded = 1u << 6, kWrongSum = 1u << 7;

// For the serial bus: where the program goes, and a table that the transmitter takes
constexpr std::uint16_t kProgram = 0x8000, kTable = 0xC000;

// The program begins behind a page that the 8051 has already, from which its vectors lead there.
constexpr std::uint8_t kPage = 0x01, kLongJump = 0x02;
constexpr std::uint16_t kEntry = kPage << 8;
constexpr auto kVectors = std::to_array<std::uint8_t>({0x00, 0x03, 0x0B, 0x13, 0x1B});

// What nobody writes, and the calibration needs: which parts of it are wanted, the count at which it begins with the
// oscillator, and the ratio of two time constants
struct Preset {
    std::uint16_t at = 0;
    std::uint8_t value = 0;
};
constexpr std::array<Preset, 4> kPresets = {{{0x059, 0x7F}, {0x062, 0x1A}, {0x063, 0x00}, {0x08B, 0x60}}};

constexpr bool runs(std::uint8_t power) { return (power & (kOn | kHeld)) == kOn; }
}  // namespace

BluetoothRadio::BluetoothRadio(RadioWires& wires)
    : RadioUnit("the Bluetooth radio", wires.diag),
      front_(registers(), [this] { controller_.rest(); }),
      controller_(wires, front_) {
    for (const std::uint8_t vector : kVectors)
        std::ranges::copy(std::array{kLongJump, kPage, vector}, controller_.program().subspan(vector).begin());
    BluetoothRadio::reset();
}

std::uint8_t BluetoothRadio::read(std::uint16_t at) {
    controller_.catch_up();
    if (at == kMemoriesReady)
        return registers()[kMemories] & 0xF;
    return at < kRegisters ? front_.radio_register(at) : RadioUnit::read(at);
}

void BluetoothRadio::write(std::uint16_t at, std::uint8_t value) {
    controller_.catch_up();
    const bool before = runs(registers()[kPower]);
    RadioUnit::write(at, value);
    const bool now = runs(registers()[kPower]);
    if (before == now)
        return;
    front_.reset();
    if (now) {
        controller_.start();
    } else {
        controller_.stop();
    }
}

void BluetoothRadio::load(std::uint16_t at, std::uint16_t value) {
    if (at < kProgram) {
        RadioUnit::load(at, value);
        return;
    }
    const bool table = at >= kTable;
    const RadioUpload::State state = table ? table_.take(at - kTable, value, {})
                                           : program_.take(at - kProgram, value, controller_.program().subspan(kEntry));
    std::uint8_t& loaded = registers()[kLoaded];
    const std::uint8_t which = table ? kTableLoaded : kProgramLoaded;
    loaded &= static_cast<std::uint8_t>(~(which | kWrongSum));
    if (state != RadioUpload::State::Comes)
        loaded |= state == RadioUpload::State::Right ? which : which | kWrongSum;
}

void BluetoothRadio::reset() {
    RadioUnit::reset();
    for (const Preset& preset : kPresets)
        registers()[preset.at] = preset.value;
    front_.reset();
    controller_.stop();
    program_.reset();
    table_.reset();
}

}  // namespace vitaemu
