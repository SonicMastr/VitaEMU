// What the user does to the console: the buttons, the sticks, the fingers on both panels, the cable at the bottom, the charger, and how it is held.
#pragma once

#include <array>
#include <cstdint>

namespace vitaemu {

// The values that the console's own programs know them by.
namespace button {
inline constexpr std::uint32_t select = 1, start = 8, up = 0x10, right = 0x20, down = 0x40, left = 0x80, l = 0x400, r = 0x800,
                               triangle = 0x1000, circle = 0x2000, cross = 0x4000, square = 0x8000, ps = 0x1'0000,
                               volume_up = 0x10'0000, volume_down = 0x20'0000, power = 0x4000'0000;
}

// What is in the headphones' socket.
enum class Jack : std::uint8_t {
    empty,
    headphones,
    headset,  // which has a microphone too
};

struct Controls {
    struct Finger {
        bool down = false;
        std::uint16_t x = 0, y = 0;  // 0-1919, 0-1087: twice the picture's
        bool operator==(const Finger&) const = default;
    };
    // Where it shall be, in tenths of a degree; it turns there. All 0: on its back, screen up.
    struct Motion {
        std::int16_t pitch = 0;  // the top edge up; 90 degrees is upright
        std::int16_t roll = 0;   // the right edge down
        std::int16_t yaw = 0;    // to the left
        bool shake = false;
        bool operator==(const Motion&) const = default;
    };
    std::uint32_t buttons = 0;                                    // the ones that are down
    std::array<std::uint8_t, 4> sticks{0x80, 0x80, 0x80, 0x80};  // left x and y, right x and y; 0 is left or up
    std::array<Finger, 6> front{};
    // On the back, at the place of the picture that they are behind. The pad there is not as high.
    static constexpr std::uint16_t kBackTop = 108, kBackBottom = 889;
    std::array<Finger, 4> back{};
    // In the connector at the bottom: one of them, or none.
    bool usb_cable = false;        // to a PC
    bool network_adapter = false;  // for a network's cable
    // The charger, which has a socket of its own.
    bool charger = false;
    // How full somebody made the battery; it counts when `turn` changes.
    struct Charge {
        std::uint8_t percent = 0;
        std::uint8_t turn = 0;
        bool operator==(const Charge&) const = default;
    };
    Charge battery{};
    bool hdmi_cable = false;       // to a monitor; it has a socket of its own
    bool memory_stick = false;     // in the memory card slot
    Jack jack = Jack::empty;
    Motion motion{};
    bool operator==(const Controls&) const = default;
};

}  // namespace vitaemu
