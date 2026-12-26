// The connector at the console's bottom, which takes one plug: the USB cable to a PC or the
// network's adapter. And the sockets of their own: HDMI and the memory card slot. What the user's keys and an input script may do with it.
#pragma once

#include <string>
#include <vector>

#include "hw/board/controls.h"
#include "machine/input_script.h"

namespace vitaemu {

class Plugs {
public:
    // Which of them there is: a PC at the end of the cable (--usb), a network (--network); and in
    // sockets of their own a monitor (--hdmi) and a card (--sd-card, --sd-adapter, --memory-stick).
    Plugs(bool pc, bool network, bool monitor = false, bool stick = false) : pc_(pc), network_(network), monitor_(monitor), stick_(stick) {}

    // The adapter is in as the console is switched on, unless there is a PC too.
    bool network_at_first() const { return network_ && !pc_; }
    bool hdmi_at_first() const { return monitor_; }
    bool stick_at_first() const { return stick_; }
    // std::invalid_argument for a script that puts in what there is not, or both at once.
    void check(const std::vector<InputStep>& steps) const;
    // In `keys` each of these two and the headphones change over when their key is pressed; `now` is what is in, and is
    // changed. The answer is why a plug does not go in, or empty.
    std::string press(const Controls& keys, Controls& now);

private:
    bool pc_, network_, monitor_, stick_;
    bool cable_key_ = false, adapter_key_ = false;  // as last seen
    Jack jack_key_ = Jack::empty;
};

}  // namespace vitaemu
