// One packet of the memory card slot's bus as its lines show it, clock by clock: for whatever is in
// the slot that is not a Memory Stick. docs/hardware/sd-adapter.md.
#pragma once

#include <cstdint>
#include <span>

#include "core/scheduler.h"
#include "hw/board/slot_adapter.h"

namespace vitaemu {

struct PacketOnLines {
    unsigned kind = 0;                 // the four bits of its code (TPC)
    bool to_card = false;
    unsigned width = 1;                // 1 or 4 data lines
    unsigned patience = 0;             // clocks that the controller waits for "ready"
    std::span<std::uint8_t> data;      // what goes, or where it comes to
};
struct PacketResult {
    std::uint64_t clocks = 0;
    bool ready = false;                // the other side was; if not, no data came
    bool sound = false;                // and the checksum of what came is right
};

// "Ready" is DATA0 changing with every clock: so many times in a row.
inline constexpr unsigned kReadyChanges = 5;

PacketResult pass(SlotAdapter& adapter, const PacketOnLines& packet, Picoseconds start, Picoseconds period);

}  // namespace vitaemu
