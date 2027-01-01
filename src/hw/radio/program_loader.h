// What the radio chip's ROM does first: it takes the chip's program from the kernel, block by block, each with a
// header before it and a checksum behind both. Until there is a copy of the ROM to run (docs/STANDINS.md, 428).
#pragma once

#include <cstdint>

#include "common/bytes.h"
#include "core/bus.h"
#include "core/diagnostics.h"

namespace vitaemu {

// CRC-32 of the polynomial 0x04C11DB7, the highest bit first, from 0, not turned round at the end.
std::uint32_t loader_checksum(ByteSpan data);

class ProgramLoader {
public:
    ProgramLoader(Bus& memories, Diagnostics& diagnostics) : bus_(memories), diag_(diagnostics) {}

    void reset();
    void take(ByteSpan data);  // at least as many as it wants; the kernel sends whole blocks of the card's
    bool complete() const { return complete_; }
    // So many bytes next. Odd: what came last was wrong, and it has to come again.
    std::uint32_t wants() const { return (body_ ? body_ : kHeader) | (again_ ? 1 : 0); }

private:
    static constexpr std::uint32_t kHeader = 16;

    Bus& bus_;
    Diagnostics& diag_;
    std::uint32_t address_ = 0, body_ = 0;  // of the block whose header is there; 0: a header is next
    bool again_ = false, complete_ = false;
};

}  // namespace vitaemu
