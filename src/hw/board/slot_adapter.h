// A passive adapter from the memory card slot to an SD card: wires, resistors and diodes, no chip.
// The SD card's clock is the slot's. docs/hardware/sd-adapter.md.
#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "hw/board/sd_card.h"

namespace vitaemu {

class SlotAdapter {
public:
    static constexpr unsigned kData0 = 0, kBusState = 4, kLines = 5;  // the slot's, as bits of Pins
    // Commands on DATA1, sectors on DATA0, and a diode that lets the controller see on DATA0
    // what the card answers on its command line.
    static constexpr const char* kWiring = "CMD=DATA1 DAT0=DATA0 DATA0~CMD";

    // `wiring` in words, with spaces or commas between them. "CMD=DATA1": a wire from one of the
    // card's CMD and DAT0 to DAT3 to one of the slot's DATA0 to DATA3 and BS, or to GND or VCC.
    // "DATA0~CMD": a diode with a resistor, through which the second, when low, pulls the first
    // low if nobody drives it. What has no wire is pulled up. std::invalid_argument says what is wrong.
    SlotAdapter(std::shared_ptr<BlockDevice> storage, Diagnostics& diag, std::string_view wiring = kWiring);

    void set_power(bool on) { card.set_power(on); }
    // What is on the slot's lines while the controller does this with them.
    std::uint8_t levels(Pins slot) const { return resolve(slot).slot; }
    // The same, and one period of the clock: both sides sample, then the card goes on.
    std::uint8_t clock(Pins slot, Picoseconds now);

    // What the card has had of it since this was asked last; empty: no clock.
    std::string report();

    SdCard card;

private:
    struct Diode {
        unsigned pulled = 0;           // a line of the slot
        bool by_card = false;          // `by` is a contact of the card
        unsigned by = 0;
    };
    struct Levels {
        std::uint8_t slot = 0, card = 0;
    };
    Levels resolve(Pins slot) const;

    std::array<std::uint8_t, kLines> contacts_{};  // of the card, on each line of the slot
    std::array<std::uint8_t, 1 << kLines> card_{};  // what the card's wires bring it from those lines
    std::uint8_t up_ = 0, open_ = 0x1F;             // lines that something pulls up; contacts without a wire
    std::vector<Diode> diodes_;
    SdCard::Heard told_;
};

}  // namespace vitaemu
