// The textures of the GPU: four words that say where one is and how it is stored, and its
// pixels taken apart. docs/hardware/gpu.md.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <list>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "hw/gpu/gpu_memory.h"

namespace vitaemu {

// Thrown for whatever the renderer has not learnt to do; it says what.
class GpuUnknown : public std::runtime_error {
public:
    explicit GpuUnknown(const std::string& what) : std::runtime_error(what) {}
};

using TextureWords = std::array<std::uint32_t, 4>;

// How a scene turns Y, Cb and Cr into red, green and blue. As the driver gives them: twelve
// numbers, two to a word; 512 of the first nine is 1, and 2 of the last three is 1/255.
using ColourWords = std::array<std::uint32_t, 6>;

struct Texture {
    // How an address outside the texture is brought back into it. The last two go on into the
    // border that the texture brings with it (rim), as far as all of it or half of it.
    enum class Outside : std::uint8_t { Repeat, Mirror, Clamp, MirrorOnce, FullBorder, HalfBorder };

    unsigned width = 0, height = 0;
    std::size_t stored = 0;    // bytes that it takes in memory, all of it
    std::uint64_t number = 0;  // which no other texture has, nor this one with other pixels
    Outside u = Outside::Repeat, v = Outside::Repeat;
    bool smooth_small = false, smooth_large = false;  // shown smaller, larger than it is: the four nearest pixels are mixed
    std::vector<std::uint32_t> pixels;                // red in the lowest byte, then green, blue and alpha
    std::vector<std::array<float, 4>> floats;         // instead of these, for formats that hold more
    // What is mixed between pixels: whole numbers, which are divided by the largest one (`most`,
    // 1 if they are given as they are) after that; 16-bit floats; or 32-bit values, which are not
    // mixed at all, whatever is asked for. Bytes are whole numbers.
    enum class Kind : std::uint8_t { Whole, Halves, Words };
    Kind kind = Kind::Whole;
    std::array<float, 4> most{255.0f, 255.0f, 255.0f, 255.0f};

    // The same picture at half the size, a quarter of it and so on
    std::vector<Texture> smaller;
    float bias = 0.0f;  // added to the level that the slopes give
    bool mixes = false;  // between the two nearest levels; else the nearest one
    bool alone = false;  // it says that there are no copies, not that there is one level

    float least = 0.0f;        // no level below this one is read
    std::vector<Texture> rim;  // one, if any: the picture with its border of one pixel around it
    std::vector<Texture> sides;  // a cube map: the faces 1 to 5 (-x, +y, -y, +z, -z); this is face 0 (+x)

    // How a program is given what is read: as it is stored, or as 16-bit or 32-bit floats.
    enum class As : std::uint8_t { Stored, Half = 2, Float = 3 };
    // How one channel is stored, where that is not a byte of 0 to 1. None: not in a form that
    // can be given as stored.
    enum class Raw : std::uint8_t { Byte, Unsigned, Signed, Half, Word, None };
    Raw raw = Raw::Byte;
    std::uint8_t raw_bits = 8;
    float raw_scale = 1.0f;     // what a value of 1 is stored as
    // Which of a texel's four values a query gets, in their order
    struct Share {
        std::uint8_t count = 4;
        std::array<std::uint8_t, 4> of{0, 1, 2, 3};
    };
    struct Shares {
        Share floats, halves;  // a register each, or two to a register
    };
    Shares for_four, for_fewer;  // of a query for all four, and of one for fewer
    Share share(As as, bool partial) const {
        const Shares& of = partial ? for_fewer : for_four;
        return as == As::Half || (as == As::Stored && raw_bits == 16) ? of.halves : as == As::Stored && raw_bits == 8 ? Share{} : of.floats;
    }
    // How many registers so many values take
    unsigned registers(As as, unsigned values) const {
        const unsigned bits = as == As::Half ? 16 : as == As::Float ? 32 : raw_bits;
        return (values * bits + 31) / 32;
    }
    // Sampled values as the registers that hold them. Gives how many.
    unsigned registers(As as, const Share& share, const float (*from)[64], std::uint32_t (*out)[64], unsigned count) const;

    // Cube maps: the face that the direction points at, and the place in it
    static void cube_place(float x, float y, float z, unsigned& face, float& u, float& v);
    const Texture& face(unsigned n) const { return n ? sides[n - 1] : *this; }
    // The level where a program gives the ways to the next pixel and to the next line, in widths of a face
    float cube_level(const float (&d)[3], const float (&across)[3], const float (&down)[3]) const;
    // The same from the directions of three pixels, that beside the first one and that below it
    float cube_level_between(const float (&d)[3], const float (&beside)[3], const float (&below)[3]) const;
    // As sample(), by directions; the levels, if any, are those of the face that is hit.
    void sample_cube(const float* x, const float* y, const float* z, const float* levels, float (*out)[64], unsigned count) const;

    // Whether it matters how large the texture is shown
    bool asks_level() const { return smooth_small != smooth_large || !smaller.empty(); }
    // The level at which pixels of the texture and of the screen have the same size, from
    // how far the place moves to the next pixel and to the next line.
    float level(float u_across, float v_across, float u_down, float v_down) const;
    // The same from the places of three pixels: the first one, that beside it and that below it
    float level_between(const float (&across)[3], const float (&down)[3]) const;
    float given_level(float level) const;  // one that a program names
    // One pixel of every place. The levels: below 0, or below -1/2 if copies could be there but are not mixed, the
    // texture is shown larger than it is, as with nullptr.
    void sample(const float* at_u, const float* at_v, const float* levels, float (*out)[64], unsigned count) const;
    // sample() and registers() in one
    unsigned read(As as, const Share& share, const float* at_u, const float* at_v, const float* levels, std::uint32_t (*out)[64], unsigned count) const;
    std::uint32_t pixel(unsigned x, unsigned y) const { return pixels[std::size_t{y} * width + x]; }
    void pixel(unsigned x, unsigned y, unsigned n, float (*out)[64]) const {
        const std::size_t at = std::size_t{y} * width + x;
        for (unsigned c = 0; c < 4; c++)
            out[c][n] = given(floats.empty() ? static_cast<float>(pixels[at] >> (8 * c) & 255) : floats[at][c], c);
    }

private:
    void sample_lanes(const float* at_u, const float* at_v, const float* levels, float (*out)[64], unsigned count) const;
    // What is stored at a place, or mixed there, as `pixels` or as `floats` have it
    std::uint32_t bytes_at(float at_u, float at_v, bool smooth) const;
    // all_whole: 16-bit floats below the least one with all its bits are 0, wherever they come up.
    void values_at(float at_u, float at_v, bool smooth, bool all_whole, float (&out)[4]) const;
    bool mixes_levels() const { return mixes && kind != Kind::Words; }
    float shown_small() const { return mixes_levels() || alone ? 0.0f : -0.5f; }  // from this level on
    bool in_bytes() const { return rim.empty() ? floats.empty() : rim[0].floats.empty(); }
    float given(float value, unsigned channel) const {
        if (kind != Kind::Whole)
            return value;
        value /= most[channel];
        return value < -1.0f && most[channel] != 1.0f ? -1.0f : value;  // -128 of 127
    }
    // Eight at once, with AVX2 (texture_eights.cpp): whether they are all of one kind that can be
    // done so, and then the same as one alone gives, or as registers() makes of it.
    bool eight_alike(const float* levels, bool& smooth) const;
    void sample_eight(const float* at_u, const float* at_v, bool smooth, float (*out)[8]) const;
    void read_eight(As as, const Share& share, const float* at_u, const float* at_v, bool smooth, std::uint32_t (*out)[64], unsigned lane) const;
};

// Where the pixels of a texture lie line by line and are given just as memory has them, 32 bits
// each: from where, and how many from a line to the next. Nothing for any other texture.
struct PlainPixels {
    std::uint32_t at;
    unsigned stride, width, height;
};
std::optional<PlainPixels> plain_pixels(const TextureWords& words);

// The compressed formats (texture_blocks.cpp). Channels come in the order in which a block holds
// them, the first one in the lowest byte.
namespace texture_blocks {
// The 16 values of a block of one channel (UBC3's alpha, UBC4, SBC4 and both halves of UBC5 and SBC5)
void ramp(const std::uint8_t* from, bool is_signed, int (&out)[16]);
void colours(unsigned kind, const std::uint8_t* from, std::uint32_t (&out)[16]);  // UBC1, 2 or 3
// PVRT or PVRT II at 4 or 2 bits a pixel: the blocks line by line, the picture they make.
void pvrt(bool second_kind, bool two_bits, const std::vector<std::array<std::uint32_t, 2>>& stored, unsigned across, unsigned down,
          std::vector<std::uint32_t>& out);
}  // namespace texture_blocks

// Textures that were taken apart before, for as long as the memory under them stays the same.
// Where in a swizzled picture of width x height (powers of 2) the element (x, y) is.
std::size_t swizzled(unsigned x, unsigned y, unsigned width, unsigned height);

class TextureCache {
    struct Kept;
    // Memory as the pages it is in
    struct Pieces {
        std::vector<std::uint8_t*> pages;  // each from its start
        std::size_t start = 0, size = 0;   // where in the first one it begins
        std::unique_ptr<std::uint8_t[]> copies;  // some of the pages, as they were
        template <typename Work>
        bool all(Work&& work) const;  // work(done, bytes, length), until one says no
        bool same(const std::vector<std::uint8_t>& as) const;
        void read(std::vector<std::uint8_t>& to) const;
    };

public:
    // What a picture that is drawn by another thread leaves to it: textures of which some
    // memory is still closed (core/ram_gate.h), because the pictures before it are drawn
    // there, or that those have not read yet. The closed pages have to stay so until load()
    // has run, which has to be after those pictures; of the others there is a copy.
    struct Later {
        std::uint64_t picture = 0, drawn = 0;  // this one's number, and up to which they are drawn
        struct Waiting {
            std::shared_ptr<Kept> kept;  // which the cache may have forgotten by then
            Pieces stored, palette;
        };
        std::vector<Waiting> waiting;
        std::vector<std::uint8_t*> pages;  // to close, as others see them
        void load();
        std::vector<const Texture*> loads() const;  // which textures that changes
    };
    // With later, the pixels may come only then; all else about the texture is there at once.
    const Texture& get(GpuView& memory, const TextureWords& words, Later* later = nullptr);
    std::function<void(std::uint64_t)> wait;  // until that picture is drawn
    std::array<ColourWords, 2> conversions{};  // of the scene
    void next_scene();
    void clear() { kept_.clear(); }
    // Those of this scene. They stay as they are for as long as somebody has them.
    std::vector<std::shared_ptr<const Texture>> used() const;

private:
    struct Kept {
        TextureWords words;
        ColourWords conversion;
        std::vector<std::uint8_t> stored, palette;
        std::shared_ptr<Texture> texture = std::make_shared<Texture>();
        unsigned unused = 0;
        std::uint64_t picture = 0;  // the last one that it was left to: until that is drawn, it belongs to the other thread
    };
    static void leave(Pieces& pieces, const std::vector<bool>& closed, Later& later);
    static void update(Kept& kept, const Pieces& stored, const Pieces& palette);
    std::list<std::shared_ptr<Kept>> kept_;
};

}  // namespace vitaemu
