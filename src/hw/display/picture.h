// Pictures in memory as the IFTUs know them: 21 pixel formats, three planes, padding at the
// end of each row. Here a picture is three planes of 10-bit components and one of alpha.
// docs/hardware/display.md.
#pragma once

#include <cstdint>
#include <vector>

#include "core/bus.h"

namespace vitaemu {

struct Planes {
    unsigned width = 0, height = 0;
    unsigned across = 1, down = 1;  // how many pixels one sample of the second and third plane stands for
    std::vector<std::uint16_t> c[3];  // red, green, blue; or Y, Cb, Cr
    std::vector<std::uint16_t> alpha;  // 0-255. Empty: the format has none, all is opaque
    unsigned wide(unsigned plane) const { return plane ? width / across : width; }
    unsigned high(unsigned plane) const { return plane ? height / down : height; }
};

// Where a colour sample that stands for two pixels in a row lies: in the middle between them, or on the
// first. Of two lines it is always in the middle.
enum class Colours { Between, OnFirst };

// The VIP's own layout. Its address has the line and the column of 8 bytes, and which of two
// memories; at[1] is where that memory begins.
inline constexpr std::uint32_t kVipPicture = 0x8014'0000;

// What is stored of a picture: all lines, or one field of it: lines 0, 2, ... or 1, 3, ..., of the brightness
// as of the colours. They are stored one after another.
enum class Lines { All, Upper, Lower };

struct Surface {
    std::uint32_t format = 0;
    unsigned width = 0, height = 0;
    Addr at[3] = {};
    unsigned padding = 0, chroma_padding = 0;  // bytes at the end of a row: plane 0; 1 and 2
};

// The matrix is not between formats of one kind, only from one to the other. 0x1000 to 0x8000
// are Converted too, though they are laid out as the packed Plain ones (Y, Cb and Cr for red, green and blue).
enum class PixelKind { Unknown, Plain, Converted };
PixelKind kind_of(std::uint32_t format);

// Whole surfaces. False: a format or a size that is not modelled, or not all of it is memory.
// What is stored has all three components for every pixel; the format may keep fewer. The size is that of the
// whole picture for one field too, which is never stored by macroblocks.
bool load_surface(Bus& bus, const Surface& from, Planes& to);
bool store_surface(Bus& bus, const Surface& to, const Planes& from, Colours colours, Lines lines = Lines::All);

// From one surface to the other where the bytes stay as they are and only change places: from a
// picture of the VIP, with at[1] set, to one of the same size with its colours in turns. False: it is
// not that, or not all of it is memory, and nothing has been written.
bool rearrange(Bus& bus, const Surface& from, const Surface& to);

struct Picture {  // what a panel shows: red in the low byte, 8 bits each
    unsigned width = 0, height = 0;
    std::vector<std::uint32_t> pixels;
};

}  // namespace vitaemu
