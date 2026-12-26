#include "hw/gpu/gpu_time.h"

#include <algorithm>
#include <bit>

namespace vitaemu {

namespace {
constexpr unsigned kTile = 32, kPortion = 1024, kFew = 32;  // draws of fewer shapes are not counted for a portion
constexpr double kPipes = 15;                               // instructions a clock that the four cores' sixteen reach

double tiles(unsigned size) { return (size + kTile - 1) / kTile; }
}  // namespace

std::uint32_t vertices_fetched(std::span<const std::uint32_t> corners) {
    std::array<std::uint32_t, 12> last;
    last.fill(UINT32_MAX);
    std::uint32_t fetched = 0;
    for (const std::uint32_t corner : corners) {
        bool there = false;
        for (const std::uint32_t one : last)
            there |= one == corner;
        if (!there)
            last[fetched++ % last.size()] = corner;
    }
    return fetched;
}

void GeometryTime::draw(const Draw& draw) {
    tiles_ += draw.tiles;
    const double work = std::max({95.0, 6.9 * draw.shapes, 2.9 * draw.shapes + draw.vertices * std::max(7.0, draw.instructions / 4.0)});
    cores_[core_] += draw.changed ? 75 : 0;
    if (draw.shapes < kFew) {
        cores_[core_] += work;
        return;
    }
    for (std::uint32_t left = draw.shapes; left;) {
        if (portion_ == kPortion) {
            portion_ = 0;
            core_ = (core_ + 1) % cores_.size();
        }
        const std::uint32_t now = std::min(left, kPortion - portion_);
        cores_[core_] += work * now / draw.shapes;
        portion_ += now;
        left -= now;
    }
}

std::uint64_t GeometryTime::clocks(unsigned width, unsigned height, unsigned samples) const {
    // The tiler has a place for each tile of the next larger power of two.
    const auto places = [](unsigned size) { return std::max(std::bit_ceil(size), kTile) / kTile; };
    const double across = places(width * (samples == 4 ? 2 : 1)), down = places(height * (samples > 1 ? 2 : 1));
    return static_cast<std::uint64_t>(30'000 + std::max(0.0, (samples > 1 ? 20.5 : 25.5) * across * down - 1'800) + 11.5 * tiles_ +
                                      *std::max_element(cores_.begin(), cores_.end()));
}

void PictureTime::draw(const Draw& draw) {
    any_ = true;
    const double each = std::max({1.45, draw.instructions + (draw.asked ? 1.6 : 0) + (draw.late ? 1.7 : 0) + (draw.opaque ? 0 : 0.2), 1.8 * draw.textures});
    const double all = draw.pixels * each / kPipes + draw.texels / 36;
    clocks_ += 3.0 * draw.shapes;
    if (draw.opaque) {
        opaque_ += draw.pixels;
        opaque_clocks_ += all;
    } else {
        clocks_ += all;
    }
}

std::uint64_t PictureTime::clocks(const Picture& p) const {
    const double pixels = double{1} * p.width * p.height;
    double all = 37'700 + 29 * tiles(p.width) * tiles(p.height) * p.samples + clocks_;
    if (opaque_ > 0)
        all += opaque_clocks_ * std::min(1.0, pixels / opaque_);
    if (any_)  // the background is seen where nothing opaque is; alone it costs nothing
        all += std::max(0.0, pixels - opaque_) * 0.096;
    all += pixels * ((p.stores ? 0.21 : 0) + (p.loads ? 0.165 : 0) + (p.wide ? 0.105 : 0));
    return static_cast<std::uint64_t>(all);
}

std::uint64_t transfer_clocks(std::uint64_t pixels, unsigned bytes, bool fills, bool halves) {
    const double each = halves ? 0.5 : fills ? 0.0625 * bytes : 0.03 + 0.063 * bytes;
    return 8'000 + static_cast<std::uint64_t>(static_cast<double>(pixels) * each);
}

}  // namespace vitaemu
