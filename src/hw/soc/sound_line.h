// A sound on its way into a mixer, frame by frame of the machine's 48,000 a second. One that
// comes at another rate is brought to that one here. docs/hardware/audio.md.
#pragma once

#include <array>
#include <cstdint>
#include <deque>
#include <memory>
#include <vector>

#include "core/scheduler.h"

namespace vitaemu {

using SoundFrame = std::array<std::int16_t, 2>;  // left, right

inline constexpr std::uint32_t kSoundRate = 48'000;
// The frame of the machine's sound that begins at a time (the nearest), and the time of a frame.
std::uint64_t sound_frame(Picoseconds time);
Picoseconds sound_time(std::uint64_t frame);

// Frames of a sound for one of the 48,000 a second, as a fraction in its lowest terms.
struct SoundRate {
    std::uint32_t frames = 1, of = 1;
    bool operator==(const SoundRate&) const = default;
};

// It holds what came in until it is taken out, as a FIFO does.
class SoundLine {
public:
    static constexpr std::uint64_t kDepth = 128;  // what waits for longer than so many frames is lost: STANDINS.md

    // Frames that begin at `at`, or that go on where the last ones ended.
    void put(std::uint64_t at, SoundRate rate, bool goes_on, const std::vector<SoundFrame>& frames);
    // The next one, if it has come by `at`; silence if not.
    SoundFrame take(std::uint64_t at);

private:
    static constexpr std::uint64_t kReach = 8;  // frames on each side that a frame between two is made of
    struct Piece {
        std::uint64_t length() const;
        SoundFrame at_place(std::uint64_t place) const;

        std::uint64_t at = 0, next = 0;  // when it begins; the next to take, in frames of the machine's
        SoundRate rate;
        std::uint64_t first = 0;  // the number of the first frame that is still here, as it came
        std::deque<SoundFrame> frames;
        // 2 * kReach for each of `rate.of` places between two frames; pieces of one rate share them.
        std::shared_ptr<const std::vector<std::int32_t>> weights;
    };
    std::deque<Piece> pieces_;
};

}  // namespace vitaemu
