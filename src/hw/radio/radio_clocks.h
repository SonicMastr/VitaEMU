// The radio chip's clocks and power (0x80002000). Most of its registers only keep what the program puts there. Those
// that answer: what board and what chip it is, which clock the processor has, whether the radio has tuned in, and the
// sources of three interrupts. What is assumed: docs/STANDINS.md, 431.
#pragma once

#include <array>
#include <cstdint>

#include "hw/radio/radio_wires.h"
#include "hw/register_list.h"

namespace vitaemu {

class RadioClocks final : public RegisterList {
public:
    static constexpr Addr kSize = 0x400;
    static constexpr unsigned kCrystal = 260;  // of the board, in units of 100 kHz

    explicit RadioClocks(RadioWires& wires);
    std::uint32_t read(Addr offset, unsigned size) override;
    void write(Addr offset, unsigned size, std::uint32_t value) override;
    void reset() override;

    Picoseconds cycle() const;                      // of the processor
    void set_tuned(bool tuned) { tuned_ = tuned; }  // the radio's oscillator has its frequency
    void raise(std::uint32_t events);               // what the chip wakes up for, and more: line 22

private:
    struct Clock {
        std::uint32_t source;  // as the program reads it
        unsigned rate;         // in units of 100 kHz
    };

    void as_the_rom_leaves_it();
    Clock clock() const;
    void tell();

    RadioWires& wires_;
    std::uint32_t events_ = 0, air_ = 0;     // what happened, a bit each, until the program clears it
    std::array<std::uint32_t, 16> fatal_{};  // behind an index
    bool tuned_ = false;
};

}  // namespace vitaemu
