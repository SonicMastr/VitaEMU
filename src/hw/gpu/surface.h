// The surfaces of a scene in memory: the colour that stays of it, and depth, stencil and mask,
// which are there before it is drawn and stay after. docs/hardware/gpu.md.
#pragma once

#include <array>
#include <cstdint>
#include <vector>

#include "hw/gpu/colours.h"
#include "hw/gpu/gpu_memory.h"

namespace vitaemu {

// Where the colour goes. A pixel is the first bytes of its output registers, its channels in the
// order that the surface's swizzle gives them, or is packed from those (colours.h).
class ColourSurface {
public:
    static constexpr unsigned kTile = 32;

    // The six words that the program at the end of a tile gives to what writes the picture.
    // width and height are of the screen. Throws GpuUnknown.
    void set_up(GpuView& memory, const std::array<std::uint32_t, 6>& words, ColourPacking::Gamma gamma, bool dither, unsigned width, unsigned height);

    bool written() const { return written_; }
    unsigned registers() const { return packing_ ? packing_->registers() : bytes_ > 4 ? 2 : 1; }
    Channels channels() const { return packing_ ? packing_->channels() : channels_; }

    // One tile of output registers: kTile x kTile of the first word, then of the second.
    void store(const std::uint32_t* pixels, unsigned tile_x, unsigned tile_y) const;

    // Whether pixels of 32 bits that lie so, line by line, are all that is written and nothing else.
    bool lies_at(std::uint32_t at, unsigned stride, unsigned width, unsigned height) const {
        return written_ && layout_ == kLinear && bytes_ == 4 && at_ == at && stride_ == stride && !left_ && !top_ && right_ == width && bottom_ == height;
    }
    // Eight pixels of such a surface as memory has them; those past its right or lower edge are the ones at the edge.
    void load_eight(unsigned x, unsigned y, std::uint32_t* to) const;
    // Asks the host for a tile of it, all at once: its lines lie far apart, and none is in the cache.
    void fetch(unsigned tile_x, unsigned tile_y) const;

    // Every page it is drawn to, for the caller to put another view of it in its place.
    template <typename Work>
    void for_pages(Work&& work) {
        for (std::uint8_t*& page : pages_)
            work(page);
    }

private:
    enum Layout : unsigned { kLinear = 0, kTiled = 1, kSwizzled = 2 };
    bool written_ = false;
    Channels channels_ = Channels::Bytes;
    Layout layout_ = kLinear;
    std::uint32_t at_ = 0;
    unsigned bytes_ = 4, channel_ = 1, count_ = 4;  // a pixel's, a channel's, and how many of those
    std::array<std::uint8_t, 4> order_{0, 1, 2, 3};  // the register's channel for each in memory
    std::optional<ColourPacking> packing_;
    unsigned stride_ = 0;                            // pixels from a line, or a line of tiles, to the next
    unsigned width_ = 0, height_ = 0;                // of the whole surface
    unsigned left_ = 0, top_ = 0, right_ = 0, bottom_ = 0;  // what is written: from, and up to before
    std::vector<std::uint8_t*> pages_;

    void put(std::size_t at, const std::uint8_t* from, std::size_t size) const;
};

class DepthSurface {
public:
    static constexpr unsigned kTile = 32;  // the surface is taken in squares of so many samples

    // What one sample has.
    struct Sample {
        float depth;
        std::uint8_t stencil, mask;
    };

    // control, and the four addresses: the depth before and after, the stencil before and
    // after. width and height are of the picture in samples. Throws GpuUnknown.
    void set_up(GpuView& memory, std::uint32_t control, const std::array<std::uint32_t, 4>& at, unsigned width, unsigned height);

    bool loads() const { return load_.planes != 0; }
    bool stores() const { return store_.planes != 0; }
    bool keeps_mask() const { return load_.planes & kMask; }

    // Every page that it reads or writes, which work may replace by another place of the same.
    template <typename Work>
    void for_pages(Work&& work) {
        for (Plane* plane : {&load_.depth, &load_.stencil, &store_.depth, &store_.stencil})
            for (std::uint8_t*& page : plane->pages)
                work(page);
    }

    // One sample, which only changes what the surface has of it.
    void load(unsigned x, unsigned y, Sample& sample) const;
    void store(unsigned x, unsigned y, const Sample& sample) const;

private:
    static constexpr unsigned kStencil = 1, kDepth = 2, kMask = 4;
    enum class Format { Float, Packed, Short };  // of the depth; Packed has the stencil too
    struct Plane {
        std::uint32_t at = 0;
        unsigned bytes = 0;  // of one sample
        std::vector<std::uint8_t*> pages;
    };
    struct Side {
        unsigned planes = 0;
        bool tiled = false;
        Format format = Format::Float;
        Plane depth, stencil;
    };

    void side(GpuView& memory, Side& side, unsigned planes, unsigned format, bool tiled, std::uint32_t depth, std::uint32_t stencil, unsigned height);
    std::uint8_t* sample_at(const Plane& plane, bool tiled, unsigned x, unsigned y) const;

    Side load_, store_;
    unsigned stride_ = 0;  // samples
};

}  // namespace vitaemu
