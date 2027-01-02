// The one Wi-Fi network in reach. Both of the console's radio chips find it: the one that is made up (wifi_chip.h) says
// so by itself, and the one that runs its program hears its access point (hw/radio/access_point.h).
#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <string_view>

#include "common/bytes.h"

namespace vitaemu {

struct WifiNetwork {
    using Address = std::array<std::uint8_t, 6>;

    static constexpr Address kAddress{0x02, 0x56, 0x49, 0x54, 0x41, 0x01};  // the access point's
    static constexpr std::string_view kName = "VitaEMU";
    static constexpr std::uint8_t kChannel = 6;
    static constexpr std::uint8_t kBetweenBeacons = 100;                    // in units of 1.024 ms
    static constexpr std::uint16_t kOpen = 0x0421, kWithPassword = 0x0431;  // what it can do
    static constexpr int kSignal = -45, kNoise = -95;                       // where the console is, in dBm
    static constexpr std::array<std::uint8_t, 16> kRates{1,    8,    0x82, 0x84, 0x8B, 0x96, 0x0C, 0x12,  // elements
                                                         0x18, 0x24, 50,   4,    0x30, 0x48, 0x60, 0x6C};
    // WPA2 with a common key, and CCMP: an element too
    static constexpr std::array<std::uint8_t, 22> kCiphers{0x30, 20,   1, 0, 0, 0x0F, 0xAC, 4,    1, 0, 0,
                                                           0x0F, 0xAC, 4, 1, 0, 0,    0x0F, 0xAC, 2, 0, 0};

    // WPA2's of a password for this network
    static Bytes master_key(const std::string& password);
};

}  // namespace vitaemu
