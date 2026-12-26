// The three parts of the GPU that work at the same time, each on one thing after the other, and
// how they hold each other up. docs/hardware/gpu.md (What takes how long), STANDINS row 103.
#pragma once

#include <array>
#include <cstdint>
#include <functional>

#include "core/scheduler.h"

namespace vitaemu {

enum class GpuPart : std::uint8_t { Geometry, Pixels, Transfers };

class GpuParts {
public:
    // now is the machine's clock, which may be ahead of the scheduler's.
    GpuParts(Scheduler& scheduler, std::function<Picoseconds()> now) : scheduler_(scheduler), now_(std::move(now)) {}
    ~GpuParts() { reset(); }
    GpuParts(const GpuParts&) = delete;
    GpuParts& operator=(const GpuParts&) = delete;

    void reset();  // nothing is done any more, and no end is told
    void set_clock(std::uint64_t hz);
    // The part has nothing to do. end: is called when it is done, and may begin something else.
    void begin(GpuPart part, std::uint64_t clocks, std::function<void()> end);
    bool busy(GpuPart part) const { return static_cast<bool>(parts_[static_cast<unsigned>(part)].end); }

    // Pixels come first: geometry beside them gets so far ahead, in clocks from its own start, and
    // then waits until they are done. A transfer beside them takes twice the time.
    static constexpr std::uint64_t kAhead = 55'000;

private:
    struct Part {
        std::uint64_t left = 0, done = 0;  // clocks, up to `since`
        Picoseconds since = 0, clock = 0;  // what one takes now; 0: it stands still
        std::uint64_t event = 0;
        std::function<void()> end;         // none: nothing to do
    };
    void count();  // what was done until now
    void plan();   // when each part is to be looked at next
    void look(unsigned part);

    Scheduler& scheduler_;
    std::function<Picoseconds()> now_;
    Picoseconds clock_ = 1'000'000 / 111;
    std::array<Part, 3> parts_;
};

}  // namespace vitaemu
