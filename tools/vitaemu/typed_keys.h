// What is held of a Bluetooth keyboard's keys while the window gives it those of the PC. Keys are as USB numbers them.
#pragma once

#include <algorithm>
#include <cstdint>

#include "hw/board/controls.h"

namespace typed_keys {

// 0 is no key. More than six at once: the seventh is not heard.
inline void press(vitaemu::Controls::Keys& keys, std::uint8_t usage, bool down) {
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

// The three that only go with others, all as the left one
constexpr std::uint8_t held(bool control, bool shift, bool alt) {
    return static_cast<std::uint8_t>((control ? 1 : 0) | (shift ? 2 : 0) | (alt ? 4 : 0));
}

}  // namespace typed_keys
