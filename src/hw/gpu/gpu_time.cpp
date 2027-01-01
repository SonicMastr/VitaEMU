#include "hw/gpu/gpu_time.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <deque>
#include <utility>

namespace vitaemu {

namespace {
constexpr unsigned kTile = 32, kPortion = 1024, kFew = 32;  // draws of fewer shapes are not counted for a portion
constexpr double kPipes = 15.6;                             // instructions a clock that the four cores' sixteen reach
constexpr double kLoaded = 0.16;  // clocks for each word that programs read from memory themselves
constexpr double kTogether = 3;   // vertices for which another task has to have its turn
// Nanoseconds for each byte: of a vertex that is kept for the picture, and of whatever is in main memory, for all
// that is read there and written comes one after the other
constexpr double kVertexByte = 0.52;
constexpr double kMain = 0.65;
constexpr double kShape = 6.3;  // and for each shape that is kept
// For each byte of a texture, and for each shape of a picture
struct Memory {
    double texel, shape;
};
constexpr Memory kKit{0.26, 5.1}, kShop{0.39, 42};

// What programs write to memory: for each line of it clocks and nanoseconds, and nanoseconds for each byte
constexpr double kLineClocks = 1.9, kLine = 51, kWritten = 0.66;

double in_clocks(double nanoseconds, double mhz) { return nanoseconds * mhz / 1000; }

unsigned tiles(unsigned size) { return (size + kTile - 1) / kTile; }
}  // namespace

std::uint32_t vertices_fetched(std::span<const std::uint32_t> corners, std::span<std::uint32_t> when) {
    // The one that goes is the one that came first, so one is there until so many others have come. The count begins
    // where those that never came are not.
    constexpr std::uint32_t kKept = 12;
    std::uint32_t fetched = kKept;
    for (const std::uint32_t corner : corners) {
        const std::uint32_t came = when[corner];
        const bool there = fetched - came < kKept;
        fetched += !there;
        when[corner] = there ? came : fetched;
    }
    return fetched - kKept;
}

void GeometryTime::draw(const Draw& draw) {
    tiles_ += std::max(0.0, draw.tiles - draw.shapes);  // the first of each shape costs nothing more
    if (draw.shapes) {
        const double kept = static_cast<double>(draw.kept) / draw.shapes;
        memory_ += kept * (kVertexByte * draw.bytes * draw.vertices + kShape * draw.shapes);
    }
    const double work = std::max(
        {102.0, 6.7 * draw.shapes, 3.8 * draw.shapes + draw.vertices * std::max(7.3, draw.instructions / 4.1)});
    const double tasks = draw.vertices / kTogether;
    add(draw.changed ? 75 : 0, 0);
    if (draw.shapes < kFew) {
        add(work, tasks);
        return;
    }
    for (std::uint32_t left = draw.shapes; left;) {
        if (portion_ == kPortion) {
            portion_ = 0;
            core_ = (core_ + 1) % cores_.size();
        }
        const std::uint32_t now = std::min(left, kPortion - portion_);
        add(work * now / draw.shapes, tasks * now / draw.shapes);
        portion_ += now;
        left -= now;
    }
}

void GeometryTime::fence(std::uint64_t clocks) {
    cores_.fill(*std::ranges::max_element(cores_) + static_cast<double>(clocks));
}

GpuWork GeometryTime::work(unsigned width, unsigned height, unsigned samples, double mhz) const {
    // The tiler has a place for each tile of the next larger power of two.
    const auto places = [](unsigned size) { return std::max(std::bit_ceil(size), kTile) / kTile; };
    const double across = places(width * (samples == 4 ? 2 : 1));
    const double down = places(height * (samples > 1 ? 2 : 1));
    const double all = (samples > 1 ? 0.78 : 1) * across * down;
    const double clocks = 20'500 + 11.6 * all + in_clocks(83'000 + std::max(0.0, 134 * all - 14'000), mhz) +
                          12.0 * tiles_ + std::max(*std::ranges::max_element(cores_), in_clocks(memory_, mhz));
    return {.clocks = static_cast<std::uint64_t>(clocks), .tasks = *std::ranges::max_element(tasks_) / clocks};
}

void PictureTime::draw(const Draw& draw) {
    // While some pixels wait for memory the cores go on with others, so the slower of the two counts.
    const double instructions = draw.instructions * (draw.branches ? kApart : 1);
    const double program = instructions + 1.2 * draw.asked + (draw.late ? 1.5 : 0) + (draw.opaque ? 0 : 0.2);
    const double each = std::max({1.55, program, 1.9 * draw.textures, kLoaded * kPipes * draw.loads});
    work_.push_back({draw.pixels, draw.pixels * each / kPipes, draw.texels, draw.written, draw.lines,
                     draw.pixels * program / kPipes * instructions / (1 + draw.asked), draw.opaque});
    main_texels_ += draw.main_texels;
    shapes_ += draw.shapes;
    drawn_ += draw.pixels > 0 ? draw.shapes : 0;
    tiles_ += draw.tiles;
}

GpuWork PictureTime::work(const Picture& p, double mhz) const {
    const Memory memory = p.shop ? kShop : kKit;
    const double pixels = double{1} * p.width * p.height;
    const double touched = std::min(pixels, tiles_ * kTile * kTile);
    double opaque = 0;
    double opaque_clocks = 0;
    double all_shapes = 0;  // pixels
    double shading = 0;
    for (const Work& w : work_) {
        double took = std::hypot(w.clocks * p.uneven, in_clocks(memory.texel * w.texels, mhz));
        // The cores hardly wait for what is written: nearly the slower of the two
        if (w.written > 0) {
            const double writes = kLineClocks * w.lines + in_clocks(kLine * w.lines + kWritten * w.written, mhz);
            took = std::pow(std::pow(took, 4) + std::pow(writes, 4), 0.25);
        }
        (w.opaque ? opaque_clocks : shading) += took;
        opaque += w.opaque ? w.pixels : 0;
        all_shapes += w.pixels;
    }
    const double seen = opaque > pixels ? pixels / opaque : 1;  // of the opaque ones
    if (shading > 0)  // the first time that a tile's pixels are not all known before any is worked out
        shading += 0.06 * touched;
    shading += opaque_clocks * seen;
    shading += std::max(0.0, touched - opaque) * 0.089;  // the background; tiles without a shape cost nothing
    // Which shapes are seen is found out at the same time, for each of their samples
    const double samples = p.samples > 1 ? 0.67 * p.samples : 1;
    const double looking = 0.0141 * samples * all_shapes + 2.3 * shapes_ + 3.5 * drawn_ +
                           in_clocks(memory.shape * shapes_ + 5.5 * drawn_, mhz);
    // And so are what goes between the tiles and either memory
    const double depths = pixels * (0.052 * p.stores + in_clocks(0.09 * p.stores + 0.23 * p.loads, mhz));
    const double main = in_clocks(kMain * (pixels * p.main + main_texels_), mhz);
    double all = 26'600 + 28 * tiles(p.width) * tiles(p.height) * p.samples + in_clocks(106'000, mhz);
    all += std::max({shading, looking, depths, main});
    all += p.wide ? 0.105 * pixels : 0;

    double program = 0;
    double texels = 0;
    for (const Work& w : work_) {
        const double part = w.opaque ? seen : 1;
        program += part * w.program;
        texels += part * w.texels;
    }
    constexpr double kColour = 0.4;  // nanoseconds for each pixel that goes to memory
    return {.clocks = static_cast<std::uint64_t>(all),
            .holds = 100 + 75 * program / all,
            .memory = std::min(1.0, in_clocks(memory.texel * texels + kColour * touched, mhz) / all)};
}

double busiest_core(std::span<const double> work, std::size_t across) {
    // The cores take turns, tile by tile in columns of eight, and where nothing is drawn is a turn as well. So tiles
    // below each other are one core's, whether or not others are free, until that one has as many to do as it can hold.
    constexpr std::size_t kColumn = 8;
    constexpr std::size_t kHeld = 8;
    struct Core {
        std::deque<double> ends;  // of the tiles that it has
        double last = 0, all = 0;
    };
    std::array<Core, 4> cores;
    double now = 0;
    double all = 0;
    std::size_t turn = 0;
    const std::size_t down = across ? work.size() / across : 0;
    const auto give = [&](double what) {
        for (;;) {
            for (std::size_t n = 0; n < cores.size(); n++) {
                Core& core = cores[(turn + n) % cores.size()];
                while (!core.ends.empty() && core.ends.front() <= now)
                    core.ends.pop_front();
                if (core.ends.size() == kHeld)
                    continue;
                core.last = std::max(core.last, now) + what;
                core.ends.push_back(core.last);
                core.all += what;
                return;
            }
            now = std::ranges::min(cores, {}, [](const Core& c) { return c.ends.front(); }).ends.front();
        }
    };
    for (std::size_t column = 0; column < across; column += kColumn) {
        for (std::size_t y = 0; y < down; y++) {
            for (std::size_t x = column; x < std::min(across, column + kColumn); x++, turn++) {
                if (const double what = work[y * across + x]; what > 0) {
                    all += what;
                    give(what);
                }
            }
        }
    }
    const double most = std::ranges::max(cores, {}, &Core::all).all;
    return all > 0 ? most * cores.size() / all : 1;
}

bool WrittenLines::comes(std::uint32_t address) {
    any_ = true;
    const std::uint32_t line = address / kLine + 1;
    auto& set = sets_[std::uint64_t{line * 0x9E37'79B1u} * kSets >> 32];
    const auto held = std::ranges::find(set, line);
    const bool there = held != set.end();
    std::rotate(set.begin(), there ? held : set.end() - 1, there ? held + 1 : set.end());
    set[0] = line;
    return !there;
}

void WrittenLines::clear() {
    if (std::exchange(any_, false))
        sets_ = {};
}

std::uint64_t TransferTime::clocks(double mhz) const {
    constexpr double kStored = 0.405;  // nanoseconds for a byte that goes to the GPU's own memory
    const double written = bytes * (kind == Kind::Halves ? 0.25 : 1);
    const double read = kind == Kind::Fills ? 0 : bytes;
    const auto each = [&] {
        if (kind == Kind::Halves)
            return 0.5;
        return kind == Kind::Fills ? 0.0625 * bytes : 0.03 + 0.063 * bytes;
    };
    const double own = to_main ? 0 : kStored * written;
    const double main = kMain * ((from_main ? read : 0) + (to_main ? written : 0));
    return 9'700 + static_cast<std::uint64_t>(static_cast<double>(pixels) *
                                              std::max(each(), in_clocks(std::max(own, main), mhz)));
}

}  // namespace vitaemu
