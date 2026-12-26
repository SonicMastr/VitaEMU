#include "machine/plugs.h"

#include <stdexcept>

namespace vitaemu {

void Plugs::check(const std::vector<InputStep>& steps) const {
    for (const InputStep& s : steps) {
        if (s.controls.usb_cable && !pc_)
            throw std::invalid_argument("the USB cable goes in, and there is nothing at its other end: say what with --usb");
        if (s.controls.network_adapter && !network_)
            throw std::invalid_argument("the network's adapter goes in, and there is no network: say which with --network");
        if (s.controls.hdmi_cable && !monitor_)
            throw std::invalid_argument("the HDMI cable goes in, and there is no monitor: --hdmi gives one");
        if (s.controls.memory_stick && !stick_)
            throw std::invalid_argument("the card goes in, and there is none: say which with --sd-card, --sd-adapter or --memory-stick");
        if (s.controls.usb_cable && s.controls.network_adapter)
            throw std::invalid_argument("the USB cable and the network's adapter are in at once, and the console has one connector for both");
    }
}

std::string Plugs::press(const Controls& keys, Controls& now) {
    std::string why;
    if (keys.usb_cable != cable_key_) {
        cable_key_ = keys.usb_cable;
        if (now.usb_cable)
            now.usb_cable = false;
        else if (!pc_)
            why = "usb: there is nothing at the other end of the cable; --usb says what is";
        else if (now.network_adapter)
            why = "usb: the network's adapter is in the connector; N takes it out";
        else
            now.usb_cable = true;
    }
    if (keys.network_adapter != adapter_key_) {
        adapter_key_ = keys.network_adapter;
        if (now.network_adapter)
            now.network_adapter = false;
        else if (!network_)
            why = "network: there is none; --network says which";
        else if (now.usb_cable)
            why = "network: the USB cable is in the connector; U takes it out";
        else
            now.network_adapter = true;
    }
    if (keys.jack != jack_key_) {
        jack_key_ = keys.jack;
        now.jack = now.jack == Jack::empty ? Jack::headphones : Jack::empty;
    }
    return why;
}

}  // namespace vitaemu
