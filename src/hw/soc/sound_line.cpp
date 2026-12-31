#include "hw/soc/sound_line.h"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace vitaemu {

namespace {
constexpr std::size_t kMost = 48'000;  // a second that nobody takes is forgotten
constexpr std::size_t kPieces = 16;
constexpr std::int64_t kUnity = 1 << 24;

std::int16_t clamped(std::int64_t v) { return static_cast<std::int16_t>(std::clamp<std::int64_t>(v, -32768, 32767)); }
constexpr Picoseconds kSecond = 1'000'000'000'000;
}  // namespace

std::uint64_t sound_frame(Picoseconds time) {
    return time / kSecond * kSoundRate + (time % kSecond * kSoundRate + kSecond / 2) / kSecond;
}

// Rounded up, so that so many frames are never over before their time.
Picoseconds sound_time(std::uint64_t frame) {
    return frame / kSoundRate * kSecond + (frame % kSoundRate * kSecond + kSoundRate - 1) / kSoundRate;
}

void SoundLine::put(std::uint64_t at, SoundRate rate, bool goes_on, const std::vector<SoundFrame>& frames) {
    if (!goes_on || pieces_.empty() || pieces_.back().rate != rate) {
        Piece piece;
        // One between two frames needs those after it, so such a sound comes a little later.
        piece.at = at + (rate.of == 1 ? 0 : (kReach + 1) * std::uint64_t{rate.of} / rate.frames + 2);
        piece.rate = rate;
        // A sinc under a cosine window; the weights of each place add up to one. A fine fraction has many.
        std::vector<std::int32_t> weights;
        const bool known = !pieces_.empty() && pieces_.back().rate == rate;
        for (std::uint32_t place = 0; !known && rate.of != 1 && place < rate.of; place++) {
            std::array<double, 2 * kReach> w{};
            double sum = 0;
            for (std::size_t n = 0; n < w.size(); n++) {
                const double x = static_cast<double>(n) + 1 - kReach - static_cast<double>(place) / rate.of;
                const double turn = std::numbers::pi * x;
                w[n] = (x == 0 ? 1 : std::sin(turn) / turn) * (0.5 + 0.5 * std::cos(turn / kReach));
                sum += w[n];
            }
            for (const double each : w)
                weights.push_back(static_cast<std::int32_t>(std::lround(each / sum * kUnity)));
        }
        piece.weights =
            known ? pieces_.back().weights : std::make_shared<const std::vector<std::int32_t>>(std::move(weights));
        pieces_.push_back(std::move(piece));
        if (pieces_.size() > kPieces)
            pieces_.pop_front();
    }
    Piece& piece = pieces_.back();
    piece.frames.insert(piece.frames.end(), frames.begin(), frames.end());
    if (piece.frames.size() > kMost) {
        const std::size_t old = piece.frames.size() - kMost;
        piece.frames.erase(piece.frames.begin(), piece.frames.begin() + static_cast<std::ptrdiff_t>(old));
        piece.first += old;
    }
}

// Behind the last frame there is still what comes of it at another rate.
std::uint64_t SoundLine::Piece::length() const {
    const std::uint64_t all = first + frames.size();
    return rate.of == 1 ? all : (all + kReach) * rate.of / rate.frames;
}

SoundFrame SoundLine::Piece::at_place(std::uint64_t place) const {
    if (rate.of == 1)
        return place < first ? SoundFrame{} : frames[static_cast<std::size_t>(place - first)];
    const std::uint64_t whole = place * rate.frames / rate.of;
    const std::uint64_t part = place * rate.frames % rate.of;
    std::int64_t sum[2] = {};
    for (std::uint64_t n = 0; n < 2 * kReach; n++) {
        const std::uint64_t which = whole + n + 1;  // counted from kReach frames in front
        if (which < first + kReach || which - kReach - first >= frames.size())
            continue;
        const SoundFrame& f = frames[static_cast<std::size_t>(which - kReach - first)];
        const std::int64_t weight = (*weights)[static_cast<std::size_t>(part * 2 * kReach + n)];
        sum[0] += weight * f[0];
        sum[1] += weight * f[1];
    }
    return {clamped((sum[0] + kUnity / 2) / kUnity), clamped((sum[1] + kUnity / 2) / kUnity)};
}

SoundFrame SoundLine::take(std::uint64_t at) {
    while (pieces_.size() > 1 && pieces_.front().next >= pieces_.front().length())
        pieces_.pop_front();
    if (pieces_.empty())
        return {};
    Piece& piece = pieces_.front();
    if (piece.at + piece.next > at)
        return {};
    if (at > kDepth)
        piece.next = std::max(piece.next, at - kDepth > piece.at ? at - kDepth - piece.at : 0);
    if (piece.next >= piece.length())
        return {};
    const SoundFrame out = piece.at_place(piece.next++);
    for (const std::uint64_t whole = piece.next * piece.rate.frames / piece.rate.of;
         !piece.frames.empty() && piece.first + (piece.rate.of == 1 ? 0 : kReach) < whole;) {
        piece.frames.pop_front();
        piece.first++;
    }
    return out;
}

}  // namespace vitaemu
