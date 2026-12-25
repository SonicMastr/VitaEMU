#include "hw/display/picture.h"

#include "common/bytes.h"

namespace vitaemu {

namespace {

constexpr unsigned kLargest = 4096;  // of a side

struct Packed {
    std::uint32_t format;
    unsigned bytes;
    unsigned shift[3], bits[3], alpha_shift, alpha_bits;
};
constexpr Packed kPacked[] = {
    {0x0001, 2, {0, 5, 11}, {5, 6, 5}, 0, 0},      {0x0002, 2, {11, 5, 0}, {5, 6, 5}, 0, 0},
    {0x0004, 2, {0, 5, 10}, {5, 5, 5}, 15, 1},     {0x0008, 2, {10, 5, 0}, {5, 5, 5}, 15, 1},
    {0x0010, 4, {0, 8, 16}, {8, 8, 8}, 24, 8},     {0x0020, 4, {16, 8, 0}, {8, 8, 8}, 24, 8},
    {0x0040, 4, {0, 10, 20}, {10, 10, 10}, 30, 2}, {0x0080, 4, {20, 10, 0}, {10, 10, 10}, 30, 2},
    {0x1000, 4, {16, 8, 0}, {8, 8, 8}, 24, 8},     {0x2000, 4, {0, 8, 16}, {8, 8, 8}, 24, 8},
    {0x4000, 4, {20, 10, 0}, {10, 10, 10}, 30, 2}, {0x8000, 4, {0, 10, 20}, {10, 10, 10}, 30, 2},
};
constexpr std::uint32_t kPlanes = 0x100, kNv12 = 0x10000, k420 = 0x20000, kMacroblocks = 0x80020000, k422 = 0x200000;

const Packed* packed(std::uint32_t format) {
    for (const Packed& p : kPacked)
        if (p.format == format)
            return &p;
    return nullptr;
}

// n bits to `to` bits: the top ones again below, so that all ones stay all ones.
std::uint32_t widen(std::uint32_t v, unsigned bits, unsigned to) {
    if (bits == 0)
        return (1u << to) - 1;
    std::uint32_t out = 0;
    int shift = static_cast<int>(to) - static_cast<int>(bits);
    for (; shift > 0; shift -= static_cast<int>(bits))
        out |= v << shift;
    return out | v >> -shift;
}

// Of the planes behind the first: how many pixels one of theirs stands for.
struct Chroma {
    unsigned across = 0, down = 0, planes = 0;
};
bool chroma_of(std::uint32_t format, Chroma& c) {
    switch (format) {
    case kPlanes: c = {1, 1, 2}; return true;
    case kNv12: c = {2, 2, 1}; return true;
    case k420: c = {2, 2, 2}; return true;
    case k422: c = {2, 1, 2}; return true;
    default: return false;
    }
}

std::uint16_t ten(std::uint8_t v) { return static_cast<std::uint16_t>(v << 2 | v >> 6); }

// Room for a picture whose colours stand for `across` by `down` pixels.
void size_planes(Planes& to, unsigned width, unsigned height, unsigned across, unsigned down) {
    to.width = width, to.height = height, to.across = across, to.down = down;
    for (unsigned i = 0; i < 3; i++)
        to.c[i].assign(std::size_t{to.wide(i)} * to.high(i), 0);
    to.alpha.clear();
}

// One row of colours out of as many as stand for it, of a picture that has them for every pixel. Across
// first, and each time what is over is cut off: measured on a dev kit (docs/hardware/display.md).
void fewer_colours(const Planes& from, unsigned plane, unsigned row, const Chroma& c, Colours colours, std::uint8_t* to, unsigned apart) {
    const std::uint16_t* const first = &from.c[plane][std::size_t{row} * c.down * from.width];
    const std::uint16_t* const last = first + (c.down - 1) * std::size_t{from.width};
    const unsigned next = c.across == 2 && colours == Colours::Between ? 1 : 0;
    for (unsigned x = 0; x < from.width / c.across; x++) {
        const unsigned at = x * c.across;
        const unsigned upper = (first[at] + first[at + next]) / 2, lower = (last[at] + last[at + next]) / 2;
        to[x * apart] = static_cast<std::uint8_t>((upper + lower) / 2 >> 2);
    }
}

// Lines of 8 KB. A macroblock is 32 bytes wide and 12 lines high: the left and right half of its
// even lines are at 0 and 16, those of the odd ones at 8 and 24, and a line of colours stands
// between two of brightness. Of 8 bytes the first pixel is the last (docs/hardware/vip.md).
bool load_vip_picture(Bus& bus, const Surface& from, Planes& to) {
    const std::uint32_t at = static_cast<std::uint32_t>(from.at[0]);
    const unsigned line = (at >> 3 & 0xFFF) | (at >> 25 & 0xF) << 12, column = at >> 15 & 0x3FF;
    const bool all = from.lines == Lines::All;
    if ((at & 7) || (!all && from.height % 2) || from.width % 16 || from.padding || from.chroma_padding || column + from.width / 4 > 1024)
        return false;
    size_planes(to, from.width, all ? from.height : from.height / 2, 2, 2);
    Bytes row(std::size_t{from.width} * 2);
    for (unsigned n = 0; n < (from.height + 15) / 16 * 12; n++) {
        if (!bus.read_block(from.at[1] + ((Addr{line} + n) << 13 | column * 8), row))
            return false;
        const bool colours = n % 3 == 1;
        const unsigned of_field = colours ? n / 3 : n / 3 * 2 + n % 3 / 2;
        for (unsigned odd = 0; odd < 2; odd++) {
            if (!all && odd != (from.lines == Lines::Lower ? 1u : 0u))
                continue;
            const unsigned y = all ? of_field * 2 + odd : of_field;  // a field has colours of its own
            if (y >= to.high(colours))
                continue;
            const auto byte = [&](unsigned x) { return ten(row[x / 8 * 16 + odd * 8 + 7 - x % 8]); };
            const std::size_t start = std::size_t{y} * to.wide(colours);
            if (!colours)
                for (unsigned x = 0; x < from.width; x++)
                    to.c[0][start + x] = byte(x);
            else
                for (unsigned x = 0; x < from.width; x++)
                    to.c[1 + x % 2][start + x / 2] = byte(x);
        }
    }
    return true;
}

// A picture macroblock by macroblock, as the codecs of Venezia have it: 256 bytes of luma for
// each, and in the second plane 64 of Cb and then 64 of Cr. The padding is of whole macroblocks.
bool macroblocks_fit(const Surface& s) { return !(s.width % 16 || s.height % 16 || s.padding % 16 || s.chroma_padding % 16); }
Addr luma_row(const Surface& s, unsigned row) { return s.at[0] + Addr{row} * (s.width + s.padding) * 16; }
Addr chroma_row(const Surface& s, unsigned row) { return s.at[1] + Addr{row} * (s.width + s.chroma_padding) * 8; }

bool load_macroblocks(Bus& bus, const Surface& from, Planes& to) {
    if (!macroblocks_fit(from))
        return false;
    size_planes(to, from.width, from.height, 2, 2);
    Bytes luma(std::size_t{from.width} * 16), chroma(std::size_t{from.width} * 8);
    for (unsigned row = 0; row < from.height / 16; row++) {
        if (!(bus.read_block(luma_row(from, row), luma) && bus.read_block(chroma_row(from, row), chroma)))
            return false;
        for (unsigned block = 0; block < from.width / 16; block++) {
            for (unsigned y = 0; y < 16; y++)
                for (unsigned x = 0; x < 16; x++)
                    to.c[0][(std::size_t{row} * 16 + y) * from.width + block * 16 + x] = ten(luma[block * 256 + y * 16 + x]);
            for (unsigned i = 0; i < 2; i++)
                for (unsigned y = 0; y < 8; y++)
                    for (unsigned x = 0; x < 8; x++)
                        to.c[1 + i][(std::size_t{row} * 8 + y) * (from.width / 2) + block * 8 + x] = ten(chroma[block * 128 + i * 64 + y * 8 + x]);
        }
    }
    return true;
}

bool store_macroblocks(Bus& bus, const Surface& to, const Planes& from, Colours colours) {
    if (!macroblocks_fit(to))
        return false;
    Bytes luma(std::size_t{to.width} * 16), chroma(std::size_t{to.width} * 8), line(to.width / 2);
    for (unsigned row = 0; row < to.height / 16; row++) {
        for (unsigned y = 0; y < 16; y++)
            for (unsigned x = 0; x < to.width; x++)
                luma[x / 16 * 256 + y * 16 + x % 16] = static_cast<std::uint8_t>(from.c[0][(std::size_t{row} * 16 + y) * to.width + x] >> 2);
        for (unsigned i = 0; i < 2; i++)
            for (unsigned y = 0; y < 8; y++) {
                fewer_colours(from, 1 + i, row * 8 + y, {2, 2, 1}, colours, line.data(), 1);
                for (unsigned x = 0; x < to.width / 2; x++)
                    chroma[x / 8 * 128 + i * 64 + y * 8 + x % 8] = line[x];
            }
        if (!(bus.write_block(luma_row(to, row), luma) && bus.write_block(chroma_row(to, row), chroma)))
            return false;
    }
    return true;
}

bool fits(const Surface& s) { return s.width && s.height && s.width <= kLargest && s.height <= kLargest; }

}  // namespace

PixelKind kind_of(std::uint32_t format) {
    Chroma c;
    if (format == kVipPicture || format == kMacroblocks)
        return PixelKind::Converted;
    if (packed(format))
        return format < 0x1000 ? PixelKind::Plain : PixelKind::Converted;
    return format == kPlanes ? PixelKind::Plain : chroma_of(format, c) ? PixelKind::Converted : PixelKind::Unknown;
}

bool load_surface(Bus& bus, const Surface& from, Planes& to) {
    if (!fits(from))
        return false;
    if (from.format == kVipPicture)
        return load_vip_picture(bus, from, to);
    if (from.lines != Lines::All)
        return false;
    if (from.format == kMacroblocks)
        return load_macroblocks(bus, from, to);
    const std::size_t width = from.width;
    Bytes row;
    if (const Packed* p = packed(from.format)) {
        size_planes(to, from.width, from.height, 1, 1);
        to.alpha.resize(to.c[0].size());
        row.resize(width * p->bytes);
        for (unsigned y = 0; y < from.height; y++) {
            if (!bus.read_block(from.at[0] + static_cast<Addr>(y * (row.size() + from.padding)), row))
                return false;
            for (std::size_t x = 0; x < width; x++) {
                const std::uint32_t v = p->bytes == 4 ? rd32(row, 4 * x) : row[2 * x] | std::uint32_t{row[2 * x + 1]} << 8;
                for (unsigned i = 0; i < 3; i++)
                    to.c[i][y * width + x] = static_cast<std::uint16_t>(widen(v >> p->shift[i] & ((1u << p->bits[i]) - 1), p->bits[i], 10));
                to.alpha[y * width + x] = static_cast<std::uint16_t>(widen(v >> p->alpha_shift & ((1u << p->alpha_bits) - 1), p->alpha_bits, 8));
            }
        }
        return true;
    }
    Chroma c;
    if (!chroma_of(from.format, c) || from.width < c.across || from.height < c.down)
        return false;
    size_planes(to, from.width, from.height, c.across, c.down);
    const bool together = c.planes == 1;  // both in one plane, in turn
    for (unsigned plane = 0; plane < 1 + c.planes; plane++) {
        const unsigned turns = plane && together ? 2 : 1;
        const std::size_t wide = to.wide(plane);
        row.resize(wide * turns);
        for (unsigned y = 0; y < to.high(plane); y++) {
            if (!bus.read_block(from.at[plane] + static_cast<Addr>(y * (row.size() + (plane ? from.chroma_padding : from.padding))), row))
                return false;
            for (unsigned i = 0; i < turns; i++)
                for (std::size_t x = 0; x < wide; x++)
                    to.c[plane + i][y * wide + x] = ten(row[x * turns + i]);
        }
    }
    return true;
}

bool store_surface(Bus& bus, const Surface& to, const Planes& from, Colours colours) {
    if (!fits(to) || from.width != to.width || from.height != to.height || from.across != 1 || from.down != 1)
        return false;
    if (to.format == kMacroblocks)
        return store_macroblocks(bus, to, from, colours);
    const std::size_t width = to.width;
    Bytes row;
    if (const Packed* p = packed(to.format)) {
        row.resize(width * p->bytes);
        for (unsigned y = 0; y < to.height; y++) {
            for (std::size_t x = 0; x < width; x++) {
                const std::size_t at = y * width + x;
                const std::uint32_t alpha = from.alpha.empty() ? 255 : from.alpha[at];
                std::uint32_t v = p->alpha_bits ? alpha >> (8 - p->alpha_bits) << p->alpha_shift : 0;
                for (unsigned i = 0; i < 3; i++)
                    v |= std::uint32_t{from.c[i][at]} >> (10 - p->bits[i]) << p->shift[i];
                for (unsigned b = 0; b < p->bytes; b++)
                    row[p->bytes * x + b] = static_cast<std::uint8_t>(v >> 8 * b);
            }
            if (!bus.write_block(to.at[0] + static_cast<Addr>(y * (row.size() + to.padding)), row))
                return false;
        }
        return true;
    }
    Chroma c;
    if (!chroma_of(to.format, c))
        return false;
    row.resize(width);
    for (unsigned y = 0; y < to.height; y++) {
        for (std::size_t x = 0; x < width; x++)
            row[x] = static_cast<std::uint8_t>(from.c[0][y * width + x] >> 2);
        if (!bus.write_block(to.at[0] + static_cast<Addr>(y * (width + to.padding)), row))
            return false;
    }
    const unsigned turns = c.planes == 1 ? 2 : 1;
    row.resize(width / c.across * turns);
    for (unsigned plane = 0; plane < c.planes; plane++)
        for (unsigned y = 0; y < to.height / c.down; y++) {
            for (unsigned i = 0; i < turns; i++)
                fewer_colours(from, 1 + plane + i, y, c, colours, row.data() + i, turns);
            if (!bus.write_block(to.at[1 + plane] + static_cast<Addr>(y * (row.size() + to.chroma_padding)), row))
                return false;
        }
    return true;
}

}  // namespace vitaemu
