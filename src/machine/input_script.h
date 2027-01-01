// What the user does, written down: a run with it goes the same way every time.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "core/scheduler.h"
#include "hw/board/controls.h"

namespace vitaemu {

struct InputStep {
    Picoseconds at = 0;  // on the machine's clock
    Controls controls;   // from then on
};

// One action a line, after its time in milliseconds; `#` begins a comment.
//   4000 press cross        until `release cross`
//   4200 release cross
//   5000 push circle        for a tenth of a second
//   6000 stick left 0 128   left or right, x and y; 128 128 is let go
//   7000 touch 480 272      in points of the picture, 960 x 544
//   7100 lift
//   8000 tap 480 272        for a tenth of a second
//   8100 touch 300 272 finger 2   another finger, 1 to 6; `tap` and `lift` too
//   8200 touch 480 272 back       on the back, 1 to 4, behind that place of the picture: lines 54 to 444
//   9000 cable in           the USB cable; `cable out`
//   9050 network in         the network's adapter; `network out`
//   9060 charger in         the charger; `charger out`
//   9070 battery 15         how full the battery is, in percent; it goes on from there
//   9080 hdmi in            the cable to the monitor; `hdmi out`
//   9090 memory stick in    in the memory card slot; `memory stick out`
//   9095 sd card in         the same slot, with --sd-card or --sd-adapter; `sd card out`
//   9100 tilt 45 -30        how it is held: pitch -90 to 90, roll -180 to 180, in degrees
//   9200 turn -90           yaw, -180 to 180; to the left is positive
//   9250 turn -50 in 3000   the same slowly, in so many milliseconds, by the shorter way; `tilt` too
//   9300 shake              until `still`
//   9400 type Hello, world  on the Bluetooth keyboard, one letter after the other; ASCII as on a US keyboard
//   9500 key enter          for a tenth of a second: enter, escape, backspace, tab, space, up, right, down, left
// The steps come in the order of their times; `start` is how things are before the first.
// std::invalid_argument, with the line's number, for a line that is none of these.
std::vector<InputStep> parse_input_script(const std::string& text, const Controls& start = {});

}  // namespace vitaemu
