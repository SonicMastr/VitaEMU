// A driver for an SD card on a passive adapter (docs/hardware/sd-adapter.md), put into the running
// console's memory in place of what the firmware's own (SceMsif) has for a Memory Stick. Nothing on the
// console's storage changes. The driver is guest/sd_adapter/driver.c, and runs on the console's
// processors like any other of its code. docs/STANDINS.md.
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace vitaemu {

struct Changed {
    std::size_t at = 0, size = 0;
};

// Finds each SceMsif in `memory` by its tables of names, which also say where its functions and those it
// calls are. The driver goes where the module has its proof of a Sony card, which nothing calls any more, and each
// function that it replaces becomes a jump to it. Doing it again changes nothing. What there is
// of its code now that may have been something else; none: there is no such module, or not one of this kind.
std::vector<Changed> put_adapter_driver(std::span<std::uint8_t> memory);

}  // namespace vitaemu
