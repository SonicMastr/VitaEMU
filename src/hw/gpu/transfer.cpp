#include "hw/gpu/transfer.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <cstring>

#include "hw/gpu/gpu_time.h"

namespace vitaemu {

namespace {
// The top byte of a surface's word, of a source position's word and of the control word.
constexpr std::uint32_t kSource = 0x40, kDestination = 0x50, kSourcePosition = 0x10;
constexpr std::uint32_t kColourKey = 2;  // the word before a key's value and mask
constexpr std::uint32_t kEnd = 0x8000'0000;  // the last word, which the driver puts after the library's
constexpr std::uint32_t kControl = 0x6000'0000, kFill = 0x10, kKeyed = 0x20, kHalve = 0x80, kKeyPass = 0x100;
enum Layout : unsigned { kLinear = 0, kTiled = 1, kSwizzled = 2 };
constexpr unsigned kRgba8888 = 6, kRgb2101010 = 13;  // formats
using Channels = std::array<unsigned, 4>;              // red, green, blue, alpha

[[noreturn]] void refuse(const char* what) { throw GpuUnknown(std::string("a transfer ") + what); }
[[noreturn]] void refuse(const char* what, std::uint32_t value) {
    char text[16];
    std::snprintf(text, sizeof text, " 0x%x", static_cast<unsigned>(value));
    throw GpuUnknown(std::string("a transfer ") + what + text);
}

enum class Kind { Colour, Yuv, Raw };
struct Format {
    Kind kind;
    unsigned bytes;         // of an element
    unsigned pixels = 1;    // in an element
    Channels widths{};      // of colours, in bits, from the lowest
    Channels places{};      // of Y, Cb and Cr: the bytes of Y0, Cb, Y1 and Cr
};

Format format_of(std::uint32_t code) {
    switch (code) {
    case 0x00:
        return {Kind::Colour, 1, 1, {8, 0, 0, 0}};
    case 0x01:
        return {Kind::Colour, 2, 1, {4, 4, 4, 4}};
    case 0x02:
        return {Kind::Colour, 2, 1, {5, 5, 5, 1}};
    case 0x03:
        return {Kind::Colour, 2, 1, {5, 6, 5, 0}};
    case 0x04:
        return {Kind::Colour, 2, 1, {8, 8, 0, 0}};
    case 0x05:
        return {Kind::Colour, 3, 1, {8, 8, 8, 0}};
    case kRgba8888:
        return {Kind::Colour, 4, 1, {8, 8, 8, 8}};
    case 0x07:  // VYUY
        return {Kind::Yuv, 4, 2, {}, {0, 1, 2, 3}};
    case 0x08:  // YVYU
        return {Kind::Yuv, 4, 2, {}, {1, 0, 3, 2}};
    case 0x09:  // UYVY
        return {Kind::Yuv, 4, 2, {}, {0, 3, 2, 1}};
    case 0x0A:  // YUYV
        return {Kind::Yuv, 4, 2, {}, {1, 2, 3, 0}};
    case kRgb2101010:
        return {Kind::Colour, 4, 1, {10, 10, 10, 2}};
    case 0x0F:
        return {Kind::Raw, 2};
    case 0x11:
        return {Kind::Raw, 4};
    case 0x12:
        return {Kind::Raw, 8};
    case 0x13:
        return {Kind::Raw, 16};
    default:
        refuse("of format", code);
    }
}

// The top bits of a value, or its bits again and again until there are enough.
unsigned resize(unsigned value, unsigned from, unsigned to) {
    if (from >= to)
        return value >> (from - to);
    unsigned wide = value, have = from;
    for (; have < to; have += from)
        wide = wide << from | value;
    return wide >> (have - to);
}
// The channels of a pixel at a depth of bits. A colour that a format lacks is 0; alpha is full
// where red, green and blue are there. Two bits of alpha beside ten of colour stay two.
Channels decode(const Format& f, std::uint32_t raw, unsigned depth) {
    Channels out{};
    for (unsigned c = 0, at = 0; c < 4; at += f.widths[c++])
        out[c] = f.widths[c] == 2 ? raw >> at : f.widths[c] ? resize(raw >> at & ((1u << f.widths[c]) - 1), f.widths[c], depth) : c == 3 && f.widths[2] ? (1u << depth) - 1 : 0;
    return out;
}
std::uint32_t encode(const Format& f, const Channels& channels, unsigned depth) {
    std::uint32_t raw = 0;
    for (unsigned c = 0, at = 0; c < 4; at += f.widths[c++])
        if (f.widths[c])
            raw |= (f.widths[c] == 2 && depth == 10 ? channels[c] : resize(channels[c], depth, f.widths[c])) << at;
    return raw;
}

std::uint32_t little(const std::uint8_t* b, unsigned bytes) {
    std::uint32_t v = 0;
    for (unsigned n = 0; n < bytes; n++)
        v |= static_cast<std::uint32_t>(b[n]) << (8 * n);
    return v;
}
void little(std::uint8_t* b, unsigned bytes, std::uint32_t v) {
    for (unsigned n = 0; n < bytes; n++)
        b[n] = static_cast<std::uint8_t>(v >> (8 * n));
}

// One side of a transfer: a surface and the rectangle in it, in pixels.
struct Side {
    Format f;
    std::uint32_t code, at;
    std::int32_t stride;  // in bytes
    unsigned layout, x = 0, y = 0, w = 0, h = 0;

    unsigned across() const { return w / f.pixels; }  // elements
    // Where element n of row is.
    std::uint32_t address(unsigned n, unsigned row) const {
        const unsigned px = n * f.pixels;
        std::uint32_t index;
        if (layout == kLinear)
            return at + static_cast<std::uint32_t>(static_cast<std::int32_t>(y + row) * stride) + (x + px) / f.pixels * f.bytes;
        if (layout == kTiled)  // tiles of 32 x 32 pixels, row by row
            index = (px / 32 + row / 32 * (w / 32)) * 1024 + row % 32 * 32 + px % 32;
        else
            index = static_cast<std::uint32_t>(swizzled(px, row, w, h));
        return at + index / f.pixels * f.bytes;
    }
};

Side side(std::uint32_t word, std::uint32_t tag, std::uint32_t at) {
    if (word >> 24 != tag || (word & 0x0020'0000) || (word >> 22 & 3) > kSwizzled)
        refuse("with the surface word", word);
    Side s{format_of(word >> 16 & 31), word >> 16 & 31, at, static_cast<std::int16_t>(word & 0xFFFF), word >> 22 & 3};
    if (at % (s.f.bytes == 3 ? 4 : s.f.bytes) || s.stride % static_cast<int>(s.f.bytes))
        refuse("of a surface that is not aligned, at", at);
    return s;
}
void place(Side& s, std::uint32_t position, std::uint32_t size) {
    if ((position | size) >> 26)
        refuse("with the position or size words", position | size);
    s.x = position >> 13;
    s.y = position & 0x1FFF;
    s.w = size >> 13;
    s.h = size & 0x1FFF;
}
// What the library demands of a rectangle and its surface.
void check(const Side& s, unsigned most = 1024) {
    if (!s.w || !s.h || s.w > most || s.h > most || s.x + s.w > 0x1FFF || s.y + s.h > 0x1FFF)
        refuse("of a size or place that the library refuses, of width", s.w);
    if (s.w % s.f.pixels || s.x % s.f.pixels)
        refuse("that splits a pair of pixels");
    if (s.layout == kLinear)
        return;
    if (s.x || s.y || s.stride != static_cast<int>(s.w / s.f.pixels * s.f.bytes))
        refuse("of a part of a tiled or swizzled surface");
    if (s.layout == kTiled && (s.w % 32 || s.h % 32 || s.f.kind == Kind::Raw))
        refuse("of a tiled surface that the library refuses");
    // Nothing says where the pairs of Y, Cb and Cr go among swizzled pixels.
    if (s.layout == kSwizzled && (!std::has_single_bit(s.w) || !std::has_single_bit(s.h) || s.f.kind == Kind::Yuv))
        refuse("of a swizzled surface that is not known");
}

// The rows from first on and before last, to their places in the whole.
void read(GpuView& memory, const Side& s, std::vector<std::uint8_t>& out, unsigned first, unsigned last) {
    const unsigned across = s.across(), bytes = s.f.bytes;
    out.resize(std::size_t{across} * s.h * bytes);
    for (unsigned row = first; row < last; row++) {
        std::uint8_t* to = out.data() + std::size_t{row} * across * bytes;
        if (s.layout == kLinear)
            memory.read(s.address(0, row), to, std::size_t{across} * bytes);
        else
            for (unsigned n = 0; n < across; n++)
                memory.read(s.address(n, row), to + n * bytes, bytes);
    }
}
std::vector<std::uint8_t> read(GpuView& memory, const Side& s) {
    std::vector<std::uint8_t> out;
    read(memory, s, out, 0, s.h);
    return out;
}
void write(GpuView& memory, std::uint32_t at, const std::uint8_t* from, std::size_t size) {
    for (std::size_t done = 0; done < size;) {
        const std::uint32_t here = at + static_cast<std::uint32_t>(done), inside = here % GpuView::kPage;
        const std::size_t length = std::min<std::size_t>(size - done, GpuView::kPage - inside);
        std::memcpy(memory.page(here) + inside, from + done, length);
        done += length;
    }
}
// A row, the lowest x first. Only the elements that wanted names, if it is not empty.
void write_row(GpuView& memory, const Side& s, unsigned row, const std::uint8_t* line, const std::vector<bool>& wanted = {}) {
    const unsigned across = s.across(), bytes = s.f.bytes;
    if (s.layout == kLinear && wanted.empty())
        return write(memory, s.address(0, row), line, std::size_t{across} * bytes);
    for (unsigned n = 0; n < across; n++)
        if (wanted.empty() || wanted[n])
            write(memory, s.address(n, row), line + n * bytes, bytes);
}
void write(GpuView& memory, const Side& s, const std::vector<std::uint8_t>& from) {
    for (unsigned row = 0; row < s.h; row++)
        write_row(memory, s, row, from.data() + std::size_t{row} * s.across() * s.f.bytes);
}

// How many pixels the engine has read and not yet written, about: where the two overlap, on the
// kit up to 384 behave as if all had been read before, from 512 or, in wide rows, 1,024 on none
// does, and between them it changes from run to run.
constexpr unsigned kAhead = 480;

struct Key {
    std::uint32_t value, mask;
    bool pass;
};

// Row by row, reading ahead: what is written may be read again if the two overlap.
void copy(GpuView& memory, const Side& from, const Side& to, const Key* key) {
    if (from.f.kind != to.f.kind || (from.f.kind == Kind::Raw && from.code != to.code))
        refuse("between formats that do not go together");
    if ((from.layout == kSwizzled && to.layout != kLinear) || (to.layout == kSwizzled && from.layout != kLinear))
        refuse("between these two layouts");
    if ((from.f.kind == Kind::Raw && from.w * from.h > (from.f.bytes == 8 ? 0x80000u : from.f.bytes == 16 ? 0x40000u : 0x100000u)))
        refuse("of more raw pixels than the library allows");
    const bool deep = from.code == kRgb2101010 && to.code == kRgb2101010;
    if (key && (from.layout != kLinear || to.layout != kLinear || from.f.kind == Kind::Raw ||
                (!deep && (from.code == kRgb2101010 || to.code == kRgb2101010))))
        refuse("with a colour key that the library refuses");
    const unsigned ahead = from.layout == kLinear && to.layout == kLinear ? (kAhead + from.w - 1) / from.w : from.h;
    const unsigned count = to.across();
    std::vector<std::uint8_t> in, out(std::size_t{count} * to.f.bytes);
    std::vector<bool> wanted(key ? count : 0);
    for (unsigned row = 0, had = 0; row < to.h; row++) {
        const unsigned need = std::min(from.h, row + ahead + 1);
        read(memory, from, in, had, need);
        had = need;
        const std::uint8_t* const line = in.data() + std::size_t{row} * count * from.f.bytes;
        if (from.code == to.code && !key) {
            write_row(memory, to, row, line);
            continue;
        }
        for (unsigned n = 0; n < count; n++) {
            const std::uint8_t* element = line + std::size_t{n} * from.f.bytes;
            std::uint8_t* result = out.data() + n * to.f.bytes;
            std::uint32_t seen = 0;  // what the key looks at
            if (from.code == to.code) {
                std::memcpy(result, element, to.f.bytes);
                if (key)
                    seen = from.f.kind == Kind::Yuv || deep ? little(element, from.f.bytes)
                                                            : encode(format_of(kRgba8888), decode(from.f, little(element, from.f.bytes), 8), 8);
            } else if (from.f.kind == Kind::Yuv) {
                for (unsigned c = 0; c < 4; c++)
                    result[to.f.places[c]] = element[from.f.places[c]];
                seen = little(result, 4);  // in the layout of the destination
            } else {
                const Channels channels = decode(from.f, little(element, from.f.bytes), 8);
                little(result, to.f.bytes, encode(to.f, channels, 8));
                seen = encode(format_of(kRgba8888), channels, 8);
            }
            if (key)
                wanted[n] = !((seen ^ key->value) & key->mask) == key->pass;
        }
        write_row(memory, to, row, out.data(), wanted);
    }
}

// To half the width and height: means of two pixels across, then of two of those, both cut down.
void halve(GpuView& memory, const Side& from, const Side& to) {
    if (from.f.kind != Kind::Colour || to.f.kind != Kind::Colour || from.layout != kLinear || to.layout != kLinear)
        refuse("that halves what is not a linear picture of colours");
    if (from.w % 2 || from.h % 2 || (from.w >= 16 && from.w % 16) || to.w != from.w / 2 || to.h != from.h / 2)
        refuse("that halves a size that the library refuses, of width", from.w);
    const bool ten = from.code == kRgb2101010, both = ten && to.code == kRgb2101010;
    const unsigned depth = ten ? 10 : 8, bytes = from.f.bytes;
    const std::vector<std::uint8_t> in = read(memory, from);
    std::vector<std::uint8_t> out(std::size_t{to.w} * to.h * to.f.bytes);
    for (unsigned y = 0; y < to.h; y++)
        for (unsigned x = 0; x < to.w; x++) {
            Channels pairs[2]{}, mean;
            for (unsigned n = 0; n < 4; n++) {
                const std::size_t at = (std::size_t{2 * y + n / 2} * from.w + 2 * x + n % 2) * bytes;
                const Channels one = decode(from.f, little(in.data() + at, bytes), depth);
                for (unsigned c = 0; c < 4; c++)
                    pairs[n / 2][c] += one[c];
            }
            for (unsigned c = 0; c < 4; c++)
                mean[c] = (pairs[0][c] / 2 + pairs[1][c] / 2) / 2 >> (ten && !both && c < 3 ? 2 : 0);
            little(out.data() + (std::size_t{y} * to.w + x) * to.f.bytes, to.f.bytes, encode(to.f, mean, both ? 10 : 8));
        }
    write(memory, to, out);
}

// The colour is red, green, blue and alpha from the lowest byte (as the destination has it
// for 10 bits), or for Y, Cb and Cr: Cr, Cb, Y and alpha.
void fill(GpuView& memory, const Side& to, std::uint32_t colour) {
    if (to.f.kind == Kind::Raw || to.layout != kLinear)
        refuse("that fills what is not a linear picture of colours");
    std::array<std::uint8_t, 4> element{};
    if (to.f.kind == Kind::Yuv) {
        const std::uint8_t y = static_cast<std::uint8_t>(colour >> 16);
        element[to.f.places[0]] = element[to.f.places[2]] = y;
        element[to.f.places[1]] = static_cast<std::uint8_t>(colour >> 8);
        element[to.f.places[3]] = static_cast<std::uint8_t>(colour);
    } else {
        little(element.data(), to.f.bytes, to.code == kRgb2101010 ? colour : encode(to.f, decode(format_of(kRgba8888), colour, 8), 8));
    }
    std::vector<std::uint8_t> row(std::size_t{to.across()} * to.f.bytes);
    for (std::size_t n = 0; n < row.size(); n++)
        row[n] = element[n % to.f.bytes];
    for (unsigned y = 0; y < to.h; y++)
        write(memory, to.address(0, y), row.data(), row.size());
}
}  // namespace

// The three forms, after a key's three words if there is one:
//   copy and halving  source, address, position, size; destination, address; control, position, size
//   fill              source, address; destination, address; control, colour, position, size
// and the end.
std::uint64_t transfer(GpuView& memory, std::vector<std::uint32_t> words) {
    if (words.empty() || words.back() != kEnd)
        refuse("without an end");
    words.pop_back();
    const bool keyed = !words.empty() && words[0] == kColourKey;
    const std::size_t first = keyed ? 3 : 0;
    if (words.size() < first + 8)
        refuse("of too few words:", static_cast<std::uint32_t>(words.size()));
    const std::uint32_t* w = words.data() + first;
    if (w[2] >> 24 == kDestination) {
        const std::uint32_t control = w[4];
        if (control != (kControl | kFill) || keyed || words.size() != 8)
            refuse("that fills, with the control word", control);
        if (w[0] != (w[2] ^ (kSource ^ kDestination) << 24) || w[1] != w[3])
            refuse("that fills, from another surface");
        Side to = side(w[2], kDestination, w[3]);
        place(to, w[6], w[7]);
        check(to);
        fill(memory, to, w[5]);
        return transfer_clocks(std::uint64_t{to.w} * to.h, to.f.bytes / to.f.pixels, true, false);
    }
    if (words.size() != first + 9 || w[2] >> 26 != kSourcePosition >> 2)  // x goes up to bit 25
        refuse("of a form that is not known, in words:", static_cast<std::uint32_t>(words.size()));
    const std::uint32_t control = w[6];
    const bool halves = control == (kControl | kHalve);
    if (keyed ? control != (kControl | kKeyed) && control != (kControl | kKeyed | kKeyPass) : control != kControl && !halves)
        refuse("with the control word", control);
    Side from = side(w[0], kSource, w[1]), to = side(w[4], kDestination, w[5]);
    place(from, w[2] & 0x03FF'FFFF, w[3]);
    place(to, w[7], w[8]);
    check(from);
    check(to);
    if (halves) {
        halve(memory, from, to);
        return transfer_clocks(std::uint64_t{from.w} * from.h, 0, false, true);
    }
    if (from.w != to.w || from.h != to.h)
        refuse("that changes the size");
    const Key key{keyed ? words[1] : 0, keyed ? words[2] : 0, (control & kKeyPass) != 0};
    copy(memory, from, to, keyed ? &key : nullptr);
    return transfer_clocks(std::uint64_t{to.w} * to.h, to.f.bytes / to.f.pixels, false, false);
}

}  // namespace vitaemu
