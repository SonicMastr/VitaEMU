// What takes frames from the air and sends them (0x8000A000), with nobody in the air: its settings are kept, it says at
// once that it has stopped or that a queue is held when it is told so, and it has its table of addresses and its clock.
// No frame comes or goes yet: docs/STANDINS.md, 436.
#pragma once

#include <array>
#include <cstdint>

#include "hw/radio/radio_wires.h"
#include "hw/register_list.h"

namespace vitaemu {

class RadioMac final : public RegisterList {
public:
    static constexpr Addr kSize = 0x1000;

    explicit RadioMac(RadioWires& wires);
    std::uint32_t read(Addr offset, unsigned size) override;
    void write(Addr offset, unsigned size, std::uint32_t value) override;
    void reset() override;

private:
    struct Entry {
        std::uint32_t low = 0, high = 0;
    };
    static constexpr unsigned kEntries = 256;

    std::uint32_t word(Addr offset);
    std::uint64_t clock() const;  // in microseconds, for everybody in a network the same
    void set_clock(std::uint64_t to) { ahead_ += to - clock(); }

    RadioWires& wires_;
    std::array<Entry, kEntries> table_{};
    std::uint64_t ahead_ = 0;  // of our own time
};

}  // namespace vitaemu
