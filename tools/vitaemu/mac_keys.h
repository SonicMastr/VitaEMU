// The keys of a Mac's keyboard by their place, as USB numbers them, and what is held of them.
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>

#include "hw/board/controls.h"

namespace mac_keys {

// By the number that a Mac has for the place, 0 to 0x7E; 0: none
inline constexpr std::array<std::uint8_t, 0x7F> kUsages = {
    0x04, 0x16, 0x07, 0x09, 0x0B, 0x0A, 0x1D, 0x1B, 0x06, 0x19, 0x64, 0x05, 0x14, 0x1A, 0x08,
    0x15,  // a s d f h g z x
    0x1C, 0x17, 0x1E, 0x1F, 0x20, 0x21, 0x23, 0x22, 0x2E, 0x26, 0x24, 0x2D, 0x25, 0x27, 0x30,
    0x12,  // y t 1 2 3 4 6 5
    0x18, 0x2F, 0x0C, 0x13, 0x28, 0x0F, 0x0D, 0x34, 0x0E, 0x33, 0x31, 0x36, 0x38, 0x11, 0x10,
    0x37,  // u [ i p enter l
    0x2B, 0x2C, 0x35, 0x2A, 0,    0x29, 0,    0,    0,    0x39, 0,    0,    0,    0,    0,
    0,  // tab space ` back
    0,    0x63, 0,    0x55, 0,    0x57, 0,    0x53, 0,    0,    0,    0x54, 0x58, 0,    0x56,
    0,  // the number pad
    0,    0,    0x62, 0x59, 0x5A, 0x5B, 0x5C, 0x5D, 0x5E, 0x5F, 0,    0x60, 0x61, 0,    0,
    0,  //
    0x3E, 0x3F, 0x40, 0x3C, 0x41, 0x42, 0,    0x44, 0,    0,    0,    0,    0,    0x43, 0,
    0x45,                                                                                       // F5 F6 F7 F3 F8 F9
    0,    0,    0,    0x4A, 0x4B, 0x4C, 0x3D, 0x4D, 0x3B, 0x4E, 0x3A, 0x50, 0x4F, 0x51, 0x52};  // and the arrows

// More than six at once: the seventh is not heard.
inline void press(vitaemu::Controls::Keys& keys, unsigned place, bool down) {
    const std::uint8_t usage = place < kUsages.size() ? kUsages[place] : 0;
    if (!usage)
        return;
    const auto at = std::ranges::find(keys.down, usage);
    if (!down) {
        if (at != keys.down.end())
            *at = 0;
    } else if (at == keys.down.end()) {
        if (const auto room = std::ranges::find(keys.down, 0); room != keys.down.end())
            *room = usage;
    }
}

// The four that only go with others, all as the left one
constexpr std::uint8_t held(bool control, bool shift, bool option) {
    return static_cast<std::uint8_t>((control ? 1 : 0) | (shift ? 2 : 0) | (option ? 4 : 0));
}

}  // namespace mac_keys
