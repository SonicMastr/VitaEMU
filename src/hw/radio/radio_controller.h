// The 8051 that each of the chip's two radios has, with its timers, the memory for its program and a time of its own:
// it runs when somebody looks at its radio, and by itself as long as it does not sleep. How fast it is, is assumed:
// docs/STANDINS.md, 437.
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>

#include "core/device.h"
#include "cpu/mcs51/mcs51.h"
#include "cpu/mcs51/mcs51_timers.h"
#include "hw/radio/radio_wires.h"

namespace vitaemu {

// How a program or a table comes into a radio, over the serial bus: first its length, then two bytes at a time, then
// the sum of all these bytes.
class RadioUpload {
public:
    enum class State : std::uint8_t { Comes, Right, Wrong };

    // `into` begins with what goes to offset 0. What has no room there is counted all the same.
    State take(std::uint16_t offset, std::uint16_t value, std::span<std::uint8_t> into);
    void reset() { left_.reset(); }

private:
    std::optional<unsigned> left_;  // bytes; nothing while the length is to come
    std::uint16_t sum_ = 0;
};

class RadioController final {
public:
    // `radio`: its external memory and the special function registers that are not the processor's or its timers'.
    RadioController(RadioWires& wires, Device& radio);
    ~RadioController() { stop(); }
    RadioController(const RadioController&) = delete;
    RadioController(RadioController&&) = delete;
    RadioController& operator=(const RadioController&) = delete;
    RadioController& operator=(RadioController&&) = delete;

    std::span<std::uint8_t> program() { return program_; }
    void start();
    void stop();
    void catch_up();
    void set_interrupt(bool active);  // INT0
    void rest() { cpu_.sleep(); }     // until it is interrupted

private:
    void plan();

    RadioWires& wires_;
    std::array<std::uint8_t, Mcs51::kProgramSize> program_{};
    Mcs51Timers timers_;
    Mcs51 cpu_;
    bool runs_ = false;
    Picoseconds since_ = 0;
    std::uint64_t turn_ = 0;  // the event for it, if there is one
};

}  // namespace vitaemu
