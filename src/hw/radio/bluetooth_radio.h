// The Bluetooth radio: its registers, which the chip's processor reaches over the serial bus, and its 8051, whose
// program comes the same way. That calibrates the radio for each of the 79 channels.
#pragma once

#include <cstdint>

#include "hw/radio/bluetooth_front_end.h"
#include "hw/radio/radio_controller.h"
#include "hw/radio/radio_units.h"
#include "hw/radio/radio_wires.h"

namespace vitaemu {

class BluetoothRadio final : public RadioUnit {
public:
    explicit BluetoothRadio(RadioWires& wires);
    std::uint8_t read(std::uint16_t at) override;
    void write(std::uint16_t at, std::uint8_t value) override;
    void load(std::uint16_t at, std::uint16_t value) override;
    void reset() override;

private:
    BluetoothFrontEnd front_;
    RadioController controller_;
    RadioUpload program_, table_;
};

}  // namespace vitaemu
