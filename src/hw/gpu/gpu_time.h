// How long the GPU takes for its work, in clocks of its own: a formula that was fitted to what
// a kit needed. docs/hardware/gpu.md (What takes how long), STANDINS row 103.
#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <vector>

#include "hw/gpu/gpu_parts.h"

namespace vitaemu {

// How many vertices are fetched for these corners: one that was among the last twelve is not again.
// when: a place for each number that a corner can have, all of them 0
std::uint32_t vertices_fetched(std::span<const std::uint32_t> corners, std::span<std::uint32_t> when);

// A command's geometry. Four cores share it in portions of 1,024 shapes, across draws.
class GeometryTime {
public:
    struct Draw {
        std::uint32_t shapes = 0;    // triangles, lines or points
        std::uint32_t vertices = 0;  // fetched
        double instructions = 0;     // that each goes through
        double tiles = 0;            // that the shapes touch, those of each counted
        std::uint32_t kept = 0;      // shapes that are in the picture: they go to memory with their vertices
        unsigned bytes = 0;          // that each of these vertices has there
        bool changed = false;        // its state is not all that of the draw before
    };
    void draw(const Draw& draw);
    void fence(std::uint64_t clocks);  // that all cores take for it, after all that was before
    // Of the picture; mhz: how fast the GPU goes, for memory does not go with it.
    GpuWork work(unsigned width, unsigned height, unsigned samples, double mhz) const;

private:
    void add(double clocks, double tasks) {  // to the core at hand
        cores_[core_] += clocks;
        tasks_[core_] += tasks;
    }
    std::array<double, 4> cores_{}, tasks_{};
    unsigned core_ = 0;
    std::uint32_t portion_ = 0;      // shapes that this core has of the one at hand
    double tiles_ = 0, memory_ = 0;  // memory_: nanoseconds
};

// A scene's picture. What an opaque draw covers is worked out once.
class PictureTime {
public:
    struct Draw {
        double pixels = 0;  // that its shapes have in the picture
        std::uint32_t shapes = 0;
        double instructions = 0;     // for each pixel
        double loads = 0;            // words of memory that it reads itself, for each pixel
        double written = 0;          // bytes that it writes there, for all pixels
        double lines = 0;            // of memory that these are in, see WrittenLines
        double tiles = 0;            // that its shapes touch, each counted once
        std::uint32_t textures = 0;  // read for each
        std::uint32_t asked = 0;     // of those: where the program itself works out where it reads
        // Bytes that come from memory for them. What the picture has read before is still near the cores.
        double texels = 0;       // from the GPU's own memory
        double main_texels = 0;  // from the console's main memory
        bool late = false;       // the program works out which pixels stay, or how deep they are
        bool opaque = true;
        bool branches = false;  // the program does
    };
    static constexpr double kApart = 1.3;  // times what an instruction of a program without branches takes
    void draw(const Draw& draw);
    struct Picture {
        unsigned width = 0, height = 0, samples = 1;
        bool wide = false;               // 64 bits a pixel
        unsigned loads = 0, stores = 0;  // bytes of a pixel's depth that come from the GPU's own memory, or go there
        unsigned main = 0;               // bytes of a pixel, whatever they are, that go between it and main memory
        bool shop = false;               // on a console from a shop, whose memory is slower than a kit's
        double uneven = 1;  // what the busiest core has to run, in shares of what each would (busiest_core)
    };
    GpuWork work(const Picture& picture, double mhz) const;

private:
    struct Work {
        double pixels, clocks, texels, written, lines;
        double program;  // clocks of its instructions alone, times how many a pixel does until it waits
        bool opaque;
    };
    std::vector<Work> work_;
    double shapes_ = 0, drawn_ = 0, tiles_ = 0;  // drawn_: those of draws that have pixels
    double main_texels_ = 0;
};

// Who draws which tile, and what follows: the work of the core that has the most, in shares of a fourth of it all.
// work: of each tile, line by line, 0 where nothing is drawn; across: tiles in a line.
double busiest_core(std::span<const double> work, std::size_t across);

// The lines of memory that programs wrote last while a tile was drawn: what goes to one of them again costs nothing.
class WrittenLines {
public:
    static constexpr std::uint32_t kLine = 32;
    bool comes(std::uint32_t address);  // whether its line was not there
    void clear();

private:
    static constexpr unsigned kSets = 192, kWays = 4;
    std::array<std::array<std::uint32_t, kWays>, kSets> sets_{};  // a line's number and 1, the last one first
    bool any_ = false;
};

// What the 2D engine does for pixels: those that are written, or, where it halves a picture, that are read
struct TransferTime {
    std::uint64_t pixels = 0;
    unsigned bytes = 0;  // of each
    enum class Kind : std::uint8_t { Copies, Fills, Halves } kind = Kind::Copies;
    bool from_main = false, to_main = false;  // main memory, and not the GPU's own
    std::uint64_t clocks(double mhz) const;
};

}  // namespace vitaemu
