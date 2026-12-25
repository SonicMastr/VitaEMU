#include "hw/board/touch_panel.h"

#include <algorithm>
#include <cstdio>

namespace vitaemu {

namespace {

constexpr std::size_t kInfo = 7, kEntry = 6, kChecksum = 3;

struct Object {
    std::uint8_t type;
    std::uint8_t size;
};
// The objects the syscon looks for, one of each. docs/STANDINS.md, 101.
constexpr Object kObjects[] = {
    {6, 6},     // commands
    {7, 4},     // power
    {9, 36},    // the touch screen
    {18, 2},    // communication
    {20, 12},   // grip
    {22, 17},   // noise
    {25, 15},   // self test
    {28, 7},    // CTE
    {34, 0x90}, // the report
    {38, 64},   // what the maker left
    {51, 16},
};
constexpr std::uint32_t kReport = 0x0E, kTested = 0x62;  // in object 34
constexpr std::uint8_t kPassed = 0xFE, kNone = 0x80;

constexpr std::uint32_t where(std::uint8_t type) {
    std::uint32_t at = kInfo + kEntry * static_cast<std::uint32_t>(std::size(kObjects)) + kChecksum;
    for (const Object& o : kObjects) {
        if (o.type == type)
            return at;
        at += o.size;
    }
    return at;  // 0: the end
}

}  // namespace

TouchPanel::TouchPanel(unsigned number, Diagnostics& diag) : number_(number), diag_(diag) { set_up(); }

void TouchPanel::set_up() {
    memory_.assign(where(0), 0);
    const std::uint8_t info[kInfo] = {0x80, 0x0A, 0x24, 0x01, 16, 14, static_cast<std::uint8_t>(std::size(kObjects))};
    std::copy(std::begin(info), std::end(info), memory_.begin());
    std::size_t at = kInfo;
    for (const Object& o : kObjects) {
        const std::uint32_t start = where(o.type);
        for (const std::uint32_t v : {std::uint32_t{o.type}, start & 0xFF, start >> 8, std::uint32_t{o.size} - 1, 0u, 0u})
            memory_[at++] = static_cast<std::uint8_t>(v);
    }
    for (unsigned id = 0; id < kTouches; id++)
        up(id);
}

void TouchPanel::select(bool on) {
    if (on && !selected_)
        count_ = address_ = 0;
    selected_ = on;
}

std::uint8_t TouchPanel::exchange(std::uint8_t sent) {
    if (!selected_)
        return 0xFF;
    const unsigned n = count_++;
    if (n < 2) {
        address_ |= std::uint32_t{sent} << 8 * n;
        return 0;
    }
    const std::uint32_t at = (address_ >> 1) + n - 2;
    if (at >= memory_.size()) {
        char text[80];
        std::snprintf(text, sizeof text, "touch panel %u: a register at 0x%x", number_, static_cast<unsigned>(at));
        diag_.stop("unknown touch register", text);
        return 0;
    }
    if (address_ & 1)
        return memory_[at];
    written(at, sent);
    return 0;
}

void TouchPanel::written(std::uint32_t at, std::uint8_t value) {
    constexpr std::uint32_t kCommands = where(6), kTest = where(25);
    if (at < kInfo + kEntry * std::size(kObjects) + kChecksum) {
        diag_.stop("unknown touch register", "a write to what the controller says of itself");
        return;
    }
    if (at >= kCommands && at < kCommands + kObjects[0].size) {
        // Done at once, and then they read 0. The first is a reset, back to the settings
        // kept, of which there are none but those it starts with.
        if (at == kCommands && value)
            set_up();
        return;
    }
    memory_[at] = value;
    if (at == kTest + 1)
        memory_[where(34) + kTested] = kPassed;
}

void TouchPanel::down(unsigned id, const Touch& touch) {
    std::uint8_t* r = &memory_[where(34) + kReport + 6 * id];
    r[0] = static_cast<std::uint8_t>(id);
    r[1] = static_cast<std::uint8_t>(touch.x);
    r[2] = static_cast<std::uint8_t>(touch.x >> 8 & 7);
    r[3] = static_cast<std::uint8_t>(touch.y);
    r[4] = static_cast<std::uint8_t>(touch.y >> 8 & 7);
    r[5] = touch.force;
}

void TouchPanel::up(unsigned id) {
    std::uint8_t* r = &memory_[where(34) + kReport + 6 * id];
    std::fill(r, r + 6, std::uint8_t{0});
    r[0] = kNone;
}

void TouchPanel::state(State& s) {
    s.bytes(memory_);
    s.value(selected_);
    s.value(count_);
    s.value(address_);
}

}  // namespace vitaemu
