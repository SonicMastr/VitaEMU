// The Wi-Fi radio: its registers, which the chip's processor reaches over the serial bus, and its 8051, whose program
// comes the same way. That calibrates the radio and then switches it from one state to the next.
#pragma once

#include <cstdint>

#include "hw/radio/radio_controller.h"
#include "hw/radio/radio_units.h"
#include "hw/radio/radio_wires.h"
#include "hw/radio/wifi_front_end.h"

namespace vitaemu {

class WifiRadio final : public RadioUnit {
public:
    explicit WifiRadio(RadioWires& wires);
    std::uint8_t read(std::uint16_t at) override;
    void write(std::uint16_t at, std::uint8_t value) override;
    void load(std::uint16_t at, std::uint16_t value) override;
    void reset() override;

    unsigned megahertz();  // what it is tuned to, in the band at 2.4 GHz

private:
    WifiFrontEnd front_;
    RadioController controller_;
    RadioUpload upload_;
};

}  // namespace vitaemu
