// What sits behind an SD host controller (Sdif): it takes commands, and may answer and move data.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "common/bytes.h"
#include "core/scheduler.h"

namespace vitaemu {

class SdifCard {
public:
    enum class Kind { None, R1, R1b, R2, R3 };
    struct Reply {
        Kind kind = Kind::None;
        std::uint32_t word = 0;               // R1, R1b: card status. R3: the OCR. SDIO's R4, R5 and R6 are like these
        std::array<std::uint8_t, 16> wide{};  // R2: the 128-bit register, byte k = bits 8k+7..8k
        Bytes data;                           // what the card then sends on the data lines
        std::size_t wants = 0;                // or the bytes it waits for: give them to `take`
        // What the card needs until its data begin, and then for all of them, or for writing all it gets.
        Picoseconds access = 0, reading = 0, writing = 0;
    };
    virtual ~SdifCard() = default;
    // False when the card does not answer: a command it does not accept in its present
    // state. A command that is not modelled at all stops the run and also returns false.
    virtual bool command(unsigned index, std::uint32_t argument, Reply& reply) = 0;
    virtual void take(ByteSpan data) = 0;  // the whole of what the last command wants
};

}  // namespace vitaemu
