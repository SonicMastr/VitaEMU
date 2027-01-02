// The radio chip's engine for the frames of WPA2 (0x9000A000). Its program prepares what the check covers before the
// data, says where the data are, and hears on line 17 when they are encrypted, or not any more. It has more ways than
// that, and there is a second engine for WEP (0x9000B000), of which only the switch is here that says whose turn it is.
#pragma once

#include <cstdint>

#include "core/bus.h"
#include "hw/radio/radio_wires.h"
#include "hw/register_list.h"

namespace vitaemu {

class FrameCipher final : public RegisterList {
public:
    static constexpr Addr kSize = 0x2000;

    FrameCipher(RadioWires& wires, Bus& memories);
    void write(Addr offset, unsigned size, std::uint32_t value) override;
    void reset() override;

private:
    void start();
    void finish(bool decrypts);
    Bytes words(Addr from, unsigned count) const;
    void tell();
    void cannot(const std::string& what) { wires_.diag.stop("radio chip cipher", what + " is not modelled"); }

    RadioWires& wires_;
    Bus& bus_;
    std::uint64_t event_ = 0;  // the end of what it does, or 0
};

}  // namespace vitaemu
