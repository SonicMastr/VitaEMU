// The performance monitor of a Cortex-A9: a cycle counter and six event counters, reached through
// p15, 0, c9, c12 to c14. By the Architecture Reference Manual (ARMv7-A, chapter C12) and the
// Cortex-A9 Technical Reference Manual (chapter 11).
#pragma once

#include <array>
#include <cstdint>
#include <stdexcept>

#include "cpu/arm/arm_group.h"

namespace vitaemu {

// What the core has done so far.
struct ArmCounts {
    std::uint64_t clocks = 0, exceptions = 0, interrupts = 0, returns = 0, contexts = 0;  // returns from exceptions
    // These are known only while the translated code counts.
    ArmGroupCounts of;
    std::uint64_t loads = 0, stores = 0, doublewords = 0, misaligned = 0;  // doublewords: that they touch
    std::uint64_t immediate_branches = 0, jumps = 0, function_returns = 0, isb = 0, dsb = 0, dmb = 0;
    std::uint64_t exclusive_done = 0, exclusive_failed = 0;  // strex that stored, and that did not
    // Of the caches, or nothing without them: ArmCaches. Waits are in clocks.
    std::uint64_t code_misses = 0, data_misses = 0, near_code_misses = 0, near_data_misses = 0, table_walks = 0,
                  evictions = 0, mispredicted = 0;
    std::uint64_t asked_others = 0, others_had = 0, code_waits = 0, load_waits = 0, store_waits = 0;
    std::uint64_t preload_asked = 0, preload_skipped = 0, preload_flushed = 0, preload_done = 0, preload_refused = 0,
                  preload_programmed = 0;  // ArmPreload
};

class ArmMonitor {
public:
    // Thrown by `write` for something that is not modelled; what() says what.
    struct Refused : std::runtime_error {
        using std::runtime_error::runtime_error;
    };
    // A register by its place: crm << 4 | opc2.
    std::uint32_t read(unsigned which, const ArmCounts& now);
    void write(unsigned which, std::uint32_t value, const ArmCounts& now);
    // A counter that runs wants what only the translated code can count.
    bool needs_code() const;
    void reset() { *this = ArmMonitor(); }

private:
    static constexpr unsigned kEvents = 6, kCycles = 31;
    static constexpr std::uint32_t kAll = 0x8000'003F;
    struct Counter {
        std::uint32_t value = 0;
        std::uint8_t event = 0;
        std::uint64_t at = 0;  // of what it counts, when `value` was right
    };

    void settle(const ArmCounts& now);
    void check() const;
    Counter& selected();

    std::array<Counter, kEvents> counters_;
    Counter cycles_;
    std::uint64_t part_ = 0;  // cycles not yet a whole 64, with the divider on
    std::uint32_t control_ = 0, enabled_ = 0, overflow_ = 0, select_ = 0;
    bool user_ = false;
};

}  // namespace vitaemu
