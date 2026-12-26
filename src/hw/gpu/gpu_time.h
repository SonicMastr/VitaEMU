// How long the GPU takes for its work, in clocks of its own: a formula that was fitted to what
// a kit needed. docs/hardware/gpu.md (What takes how long), STANDINS row 103.
#pragma once

#include <array>
#include <cstdint>
#include <span>

namespace vitaemu {

// How many vertices are fetched for these corners: one that was among the last twelve is not again.
std::uint32_t vertices_fetched(std::span<const std::uint32_t> corners);

// A command's geometry. Four cores share it in portions of 1,024 shapes, across draws.
class GeometryTime {
public:
    struct Draw {
        std::uint32_t shapes = 0;        // triangles, lines or points
        std::uint32_t vertices = 0;      // fetched
        std::uint32_t instructions = 0;  // of the program that each goes through
        double tiles = 0;                // that the shapes touch, those of each counted
        bool changed = false;            // its state is not all that of the draw before
    };
    void draw(const Draw& draw);
    std::uint64_t clocks(unsigned width, unsigned height, unsigned samples) const;  // of the picture

private:
    std::array<double, 4> cores_{};
    unsigned core_ = 0;
    std::uint32_t portion_ = 0;  // shapes that this core has of the one at hand
    double tiles_ = 0;
};

// A scene's picture. What an opaque draw covers is worked out once.
class PictureTime {
public:
    struct Draw {
        double pixels = 0;               // that its shapes have in the picture
        std::uint32_t shapes = 0;
        std::uint32_t instructions = 0;  // of the program of each pixel
        std::uint32_t textures = 0;      // read for each
        double texels = 0;               // bytes that come from memory for them
        bool asked = false;              // the program works out where it reads
        bool late = false;               // or which pixels stay, or how deep they are
        bool opaque = true;
    };
    void draw(const Draw& draw);
    struct Picture {
        unsigned width = 0, height = 0, samples = 1;
        bool wide = false;                 // 64 bits a pixel
        bool loads = false, stores = false;  // depth from memory, to memory
    };
    std::uint64_t clocks(const Picture& picture) const;

private:
    bool any_ = false;
    double opaque_ = 0, opaque_clocks_ = 0, clocks_ = 0;
};

// The 2D engine: bytes for each pixel that is written; halves: pixels are those that are read.
std::uint64_t transfer_clocks(std::uint64_t pixels, unsigned bytes, bool fills, bool halves);

}  // namespace vitaemu
