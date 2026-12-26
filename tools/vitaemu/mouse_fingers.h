// The window's mouse as fingers on the console. No window is needed for it.
#pragma once

#include <algorithm>
#include <cstdint>

#include "hw/board/controls.h"

// One finger while the left button is down: on the front, or on the back if that was asked for as it
// went down. A second one is opposite, as far from the middle on the other side: to zoom.
class MouseFingers {
public:
    void press(bool back) { on_ = true, back_ = back; }
    // Where it is, 0-1919 and 0-1087
    void move(vitaemu::Controls& c, unsigned x, unsigned y, bool two) const {
        if (!on_)
            return;
        using vitaemu::Controls;
        const unsigned top = back_ ? Controls::kBackTop : 0, bottom = back_ ? Controls::kBackBottom : 1087;
        const auto at = [](unsigned to_x, unsigned to_y) { return Controls::Finger{true, static_cast<std::uint16_t>(to_x), static_cast<std::uint16_t>(to_y)}; };
        Controls::Finger* const fingers = back_ ? c.back.data() : c.front.data();
        y = std::clamp(y, top, bottom);
        fingers[0] = at(x, y);
        if (two)
            fingers[1] = at(1919 - x, top + bottom - y);
        else
            fingers[1].down = false;
    }
    void lift(vitaemu::Controls& c) {
        on_ = false;
        for (unsigned n = 0; n < 2; n++)
            c.front[n].down = c.back[n].down = false;
    }

private:
    bool on_ = false, back_ = false;
};
