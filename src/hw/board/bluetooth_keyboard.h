// A Bluetooth keyboard as it is from the other end of the link: L2CAP's channels, the description of itself that it has
// for SDP, and HID's reports. The radio, with the pairing, is BluetoothHalf's.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <string_view>
#include <vector>

#include "common/bytes.h"
#include "hw/board/controls.h"

namespace vitaemu {

class BluetoothKeyboard {
public:
    static constexpr std::string_view kName = "VitaEMU Keyboard";
    static constexpr std::uint32_t kClass = 0x002540;                                     // a peripheral: a keyboard
    static constexpr std::array<std::uint8_t, 6> kAddress = {2, 0x56, 0x45, 0, 0, 0x4B};  // nobody's

    std::function<void(Bytes)> on_send;  // a packet of L2CAP's to the console

    // The link is there or gone. `calls`: it was the keyboard that wanted it, so it opens the channels itself.
    void linked(bool up, bool calls = false);
    void take(ByteSpan packet);
    void set_keys(const Controls::Keys& keys);
    bool ready() const;  // the console hears its keys

private:
    struct Channel {
        unsigned service = 0, own = 0, theirs = 0;
        bool heard = false, agreed = false;  // the console's wishes for it, and its yes to the keyboard's
        bool open() const { return theirs && heard && agreed; }
    };
    void send(unsigned channel, const Bytes& data);
    void signal(std::uint8_t code, std::uint8_t number, const Bytes& body);
    void signals(ByteSpan data);
    void call(unsigned service);
    void configure(const Channel& channel);
    void describe(const Channel& channel, ByteSpan question);  // SDP
    void control(const Channel& channel, ByteSpan data);       // HID's
    void report();
    Channel* own(unsigned id);
    const Channel* of(unsigned service) const;

    std::vector<Channel> channels_;
    unsigned next_ = 0x40;
    std::uint8_t number_ = 1;  // of the keyboard's own requests
    bool calls_ = false;
    Controls::Keys keys_{}, told_{};
};

}  // namespace vitaemu
