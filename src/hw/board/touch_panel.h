// A touch panel's controller: an Atmel maXTouch. A block that says what it is, a table of
// its objects, and their registers, by address, over SPI. docs/hardware/touch.md.
#pragma once

#include <cstdint>

#include "common/bytes.h"
#include "core/diagnostics.h"
#include "core/state.h"

namespace vitaemu {

struct Touch {
    unsigned x = 0, y = 0;  // 0-1919, 0-1087
    std::uint8_t force = 128;
};

class TouchPanel {
public:
    static constexpr unsigned kTouches = 8;

    // `number`: 0 the front, 1 the back.
    TouchPanel(unsigned number, Diagnostics& diag);

    void select(bool on);
    std::uint8_t exchange(std::uint8_t sent);

    // What a finger does: `id` 0-7 is that finger for as long as it stays down.
    void down(unsigned id, const Touch& touch);
    void up(unsigned id);
    void state(State& s);

private:
    void set_up();
    void written(std::uint32_t address, std::uint8_t value);

    const unsigned number_;
    Diagnostics& diag_;
    Bytes memory_;
    bool selected_ = false;
    unsigned count_ = 0;            // bytes of this exchange
    std::uint32_t address_ = 0;     // twice the register's; bit 0: a read
};

}  // namespace vitaemu
