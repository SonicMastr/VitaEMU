#include "hw/radio/radio_front_end.h"

#include <algorithm>

#include "cpu/mcs51/mcs51.h"

namespace vitaemu {

std::uint8_t RadioFrontEnd::number(Addr offset) const {
    const auto n = static_cast<std::uint8_t>(offset);
    if (offset < Mcs51::kSpecial || std::ranges::find(there_, n) == there_.end())
        throw UnmappedOffset(name(), offset);
    return n;
}

std::uint32_t RadioFrontEnd::read(Addr offset, unsigned /*size*/) {
    return is_register(offset) ? radio_register(static_cast<std::uint16_t>(offset - at_)) : special(number(offset));
}

void RadioFrontEnd::write(Addr offset, unsigned /*size*/, std::uint32_t value) {
    const auto byte = static_cast<std::uint8_t>(value);
    if (is_register(offset)) {
        registers_[offset - at_] = byte;
    } else {
        set_special(number(offset), byte);
    }
}

}  // namespace vitaemu
