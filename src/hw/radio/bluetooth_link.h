// The Bluetooth link controller (0x90010000), with no connection: it has Bluetooth's clock and two timers that count
// its slots, keeps its settings, and has a way of its own to the registers of the Bluetooth radio. Beside it is a
// memory that the chip's processor shares with it. Nothing goes over the air yet: docs/STANDINS.md, 440.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "core/device.h"
#include "hw/radio/radio_serial.h"
#include "hw/radio/radio_wires.h"

namespace vitaemu {

class BluetoothLink final : public Device {
public:
    static constexpr Addr kSize = 0x1000;
    static constexpr std::size_t kMemorySize = 0x1872;  // what the program clears of it

    BluetoothLink(RadioWires& wires, SerialUnit& radio) : wires_(wires), radio_(radio) {}
    const char* name() const override { return "radio chip Bluetooth link"; }
    std::uint32_t read(Addr offset, unsigned size) override;
    void write(Addr offset, unsigned size, std::uint32_t value) override;
    void reset() override;

private:
    static constexpr unsigned kTimers = 2, kLinkCount = 4;
    struct Timer {
        std::uint64_t ends = 0;  // the slot at which it has counted down
        std::uint64_t event = 0;
    };

    std::uint16_t half(Addr at) const;
    void set_half(Addr at, std::uint16_t value);
    std::uint16_t& kept(Addr at) { return registers_[at / 2]; }
    std::uint16_t kept(Addr at) const { return registers_[at / 2]; }

    std::uint64_t slots() const;  // since the chip's reset
    std::uint32_t clock(unsigned link) const;
    std::uint16_t left(unsigned n) const;
    std::uint16_t due() const;  // a bit for each timer that has counted down and may say so
    void begin(unsigned n, std::uint16_t count);
    void line() const;
    void reach_radio(std::uint16_t how);

    RadioWires& wires_;
    SerialUnit& radio_;
    std::array<std::uint16_t, kSize / 2> registers_{};
    std::array<Timer, kTimers> timers_{};
    std::array<std::uint32_t, kLinkCount> ahead_{};  // the clock of each link, of our own
    Picoseconds began_ = 0;
};

}  // namespace vitaemu
