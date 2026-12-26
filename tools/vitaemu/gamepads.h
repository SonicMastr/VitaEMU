// A PC's game controllers as the console's buttons, sticks and back pad. No window is needed for it.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <span>

#include "hw/board/controls.h"

namespace gamepads {

using vitaemu::Controls;
namespace button = vitaemu::button;

struct Pad {
    std::uint32_t buttons = 0;     // the console's
    std::array<int, 4> sticks{};   // left x and y, right x and y: -32767 left or up to 32767
    std::array<Controls::Finger, 2> back{};
    bool operator==(const Pad&) const = default;
};

// What the keys hold with what the controller holds. A stick near its middle leaves it to the keys.
inline Controls with(Controls c, const Pad& pad) {
    c.buttons |= pad.buttons;
    for (unsigned first : {0u, 2u}) {
        constexpr double kEnd = 32767, kRest = kEnd / 8;  // worn sticks do not come back to 0
        const double x = pad.sticks[first], y = pad.sticks[first + 1], away = std::hypot(x, y);
        if (away <= kRest)
            continue;
        const double scale = (away - kRest) / (kEnd - kRest) / away;
        const auto at = [&](double v) { return static_cast<std::uint8_t>(std::clamp(std::lround(127.5 + 127.5 * v * scale), 0L, 255L)); };
        c.sticks[first] = at(x), c.sticks[first + 1] = at(y);
    }
    for (std::size_t n = 0; n < pad.back.size(); n++)
        if (pad.back[n].down)
            c.back[n] = pad.back[n];
    return c;
}

// As XInput tells it. The console has one button on each shoulder: the triggers are the same ones.
inline Pad xbox(std::uint16_t held, std::uint8_t left_trigger, std::uint8_t right_trigger, const std::array<std::int16_t, 4>& sticks) {
    static constexpr struct {
        std::uint16_t bit;
        std::uint32_t button;
    } kButtons[] = {{0x0001, button::up},     {0x0002, button::down},  {0x0004, button::left},    {0x0008, button::right},
                    {0x0010, button::start},  {0x0020, button::select}, {0x0100, button::l},      {0x0200, button::r},
                    {0x0400, button::ps},     {0x1000, button::cross}, {0x2000, button::circle},  {0x4000, button::square},
                    {0x8000, button::triangle}};
    constexpr std::uint8_t kPressed = 64;
    constexpr std::uint16_t kBothSticks = 0x00C0;
    Pad pad;
    for (const auto& b : kButtons)
        if (held & b.bit)
            pad.buttons |= b.button;
    pad.buttons |= (left_trigger >= kPressed ? button::l : 0) | (right_trigger >= kPressed ? button::r : 0);
    if ((held & kBothSticks) == kBothSticks)  // Windows may keep the middle button to itself
        pad.buttons |= button::ps;
    const auto end = [](int v) { return std::clamp(v, -32767, 32767); };
    pad.sticks = {end(sticks[0]), end(-sticks[1]), end(sticks[2]), end(-sticks[3])};  // XInput: up is more
    return pad;
}

constexpr std::uint16_t kSony = 0x054C;

// A HID report of a DUALSHOCK 4 or a DualSense, its number first; nothing if it is another device or report. The
// touch pad is the console's back pad.
inline std::optional<Pad> sony(std::uint16_t product, std::span<const std::uint8_t> report) {
    const bool four = product == 0x05C4 || product == 0x09CC || product == 0x0BA0, sense = product == 0x0CE6 || product == 0x0DF2;
    if ((!four && !sense) || report.empty())
        return std::nullopt;
    // Where the sticks, the buttons and the fingers are. By Bluetooth both begin with a short report without fingers.
    std::size_t sticks = 1, buttons = 5, touch = 0;
    unsigned lines = 942;
    if (report[0] == 0x01 && report.size() != 64) {  // Windows fills it up to the longest one's length
    } else if (four && (report[0] == 0x01 || report[0] == 0x11)) {
        const std::size_t further = report[0] == 0x11 ? 2 : 0;
        sticks += further, buttons += further, touch = 35 + further;
    } else if (sense && (report[0] == 0x01 || report[0] == 0x31)) {
        const std::size_t further = report[0] == 0x31 ? 1 : 0;
        sticks += further, buttons = 8 + further, touch = 33 + further, lines = 1080;
    } else {
        return std::nullopt;
    }
    if (report.size() < std::max(buttons + 3, touch ? touch + 8 : 0))
        return std::nullopt;

    Pad pad;
    for (std::size_t axis = 0; axis < 4; axis++)
        pad.sticks[axis] = std::clamp((2 * report[sticks + axis] - 255) * 32767 / 255, -32767, 32767);
    static constexpr std::uint32_t kAround[8] = {button::up,   button::up | button::right,  button::right, button::right | button::down,
                                                 button::down, button::down | button::left, button::left,  button::left | button::up};
    if (const unsigned way = report[buttons] & 15; way < 8)
        pad.buttons |= kAround[way];
    static constexpr struct {
        std::uint8_t byte, bit;
        std::uint32_t button;
    } kButtons[] = {{0, 0x10, button::square}, {0, 0x20, button::cross}, {0, 0x40, button::circle}, {0, 0x80, button::triangle},
                    {1, 0x01, button::l},      {1, 0x02, button::r},     {1, 0x04, button::l},      {1, 0x08, button::r},
                    {1, 0x10, button::select}, {1, 0x20, button::start}, {2, 0x01, button::ps}};
    for (const auto& b : kButtons)
        if (report[buttons + b.byte] & b.bit)
            pad.buttons |= b.button;
    for (std::size_t n = 0; touch && n < pad.back.size(); n++) {
        const std::uint8_t* at = &report[touch + 4 * n];
        const unsigned x = at[1] | (at[2] & 15u) << 8, y = at[2] >> 4 | at[3] << 4;
        constexpr unsigned kHigh = Controls::kBackBottom - Controls::kBackTop;
        if (!(at[0] & 0x80))
            pad.back[n] = {true, static_cast<std::uint16_t>(std::min(x, 1919u)), static_cast<std::uint16_t>(Controls::kBackTop + std::min(y, lines - 1) * kHigh / (lines - 1))};
    }
    return pad;
}

}  // namespace gamepads
