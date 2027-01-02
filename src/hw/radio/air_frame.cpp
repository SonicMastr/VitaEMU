#include "hw/radio/air_frame.h"

#include <algorithm>

namespace vitaemu {

namespace {
constexpr Picoseconds kMicrosecond = 1'000'000;
constexpr Picoseconds kLongBegin = 192 * kMicrosecond;  // at 1, 2, 5.5 and 11 Mbit/s, before the frame itself
constexpr Picoseconds kShortBegin = 20 * kMicrosecond;  // at the others
constexpr Picoseconds kBit = 10 * kMicrosecond;         // at 100 kbit/s
constexpr std::size_t kCheckSequence = 4;

bool begins_long(unsigned rate) { return rate == 10 || rate == 20 || rate == 55 || rate == 110; }
}  // namespace

AirAddress AirFrame::address(std::size_t at) const {
    AirAddress out{};
    std::ranges::copy(sub(data, at, out.size()), out.begin());
    return out;
}

Picoseconds AirFrame::takes() const {
    const std::uint64_t bits = 8 * (data.size() + kCheckSequence);
    return (begins_long(rate) ? kLongBegin : kShortBegin) + bits * kBit / rate;
}

}  // namespace vitaemu
