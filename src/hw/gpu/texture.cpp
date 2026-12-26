#include "core/ram_gate.h"
#include "hw/gpu/texture.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <utility>

#include "hw/gpu/lanes.h"
#include "hw/gpu/usse.h"

namespace vitaemu {

// The bits of x and y are taken in turns, y first, for as long as both have some.
std::size_t swizzled(unsigned x, unsigned y, unsigned width, unsigned height) {
    const unsigned shared = static_cast<unsigned>(std::countr_zero(std::min(width, height)));
    std::size_t at = 0;
    for (unsigned n = 0; n < shared; n++)
        at |= static_cast<std::size_t>((y >> n & 1) | (x >> n & 1) << 1) << (2 * n);
    return at | static_cast<std::size_t>((width > height ? x : y) >> shared) << (2 * shared);
}

namespace {
std::string hex(std::uint32_t v) {
    char text[16];
    std::snprintf(text, sizeof text, "0x%x", static_cast<unsigned>(v));
    return text;
}

enum class Layout { Swizzled = 0, Linear = 3, Tiled = 4, Strided = 6 };
enum Format : std::uint32_t {
    kU8 = 0x00, kS8, kU4444, kU8332, kU1555, kU565, kS5S5U6, kU8U8, kS8S8, kU16, kS16, kF16, kU8888, kS8888, kU2101010,
    kU16U16, kS16S16, kF16F16, kF32, kF32M, kX8S8S8U8, kX8U24, kU32 = 0x17, kS32, kSe5M999, kF11F11F10, kF16x4, kU16x4,
    kS16x4, kF32F32, kU32U32,
    kPvrt2 = 0x80, kPvrt4, kPvrtII2, kPvrtII4, kBc1 = 0x85, kBc2, kBc3, kUbc4, kSbc4, kUbc5, kSbc5,
    kYuv420P2 = 0x90, kYuv420, kYuv422, kP4 = 0x94, kP8, kU888 = 0x98, kS888, kF101010,
};

struct Info {
    unsigned bits;      // of a pixel, or of a block
    unsigned channels;  // how many the swizzle puts in their places
    bool gamma;         // can be turned from sRGB
    unsigned wide = 1, high = 1;  // the pixels of a block
};

Info info_of(std::uint32_t format) {
    switch (format) {
    case kU8: return {8, 1, true};
    case kS8: return {8, 1, false};
    case kU4444: case kU8332: case kU1555: return {16, 4, true};
    case kU565: return {16, 3, true};
    case kS5S5U6: return {16, 3, false};
    case kU8U8: return {16, 2, true};
    case kS8S8: return {16, 2, false};
    case kU16: case kS16: case kF16: return {16, 1, false};
    case kU8888: return {32, 4, true};
    case kS8888: case kU2101010: case kF101010: return {32, 4, false};
    case kU16U16: case kS16S16: case kF16F16: return {32, 2, false};
    case kF32: case kF32M: case kU32: case kS32: case kX8U24: return {32, 1, false};
    case kX8S8S8U8: case kSe5M999: case kF11F11F10: return {32, 3, false};
    case kF16x4: case kU16x4: case kS16x4: return {64, 4, false};
    case kF32F32: case kU32U32: return {64, 2, false};
    case kPvrt2: case kPvrtII2: return {64, 4, true, 8, 4};
    case kPvrt4: case kPvrtII4: return {64, 4, true, 4, 4};
    case kBc1: return {64, 4, true, 4, 4};
    case kBc2: case kBc3: return {128, 4, true, 4, 4};
    case kUbc4: return {64, 1, true, 4, 4};
    case kSbc4: return {64, 1, false, 4, 4};
    case kUbc5: return {128, 2, true, 4, 4};
    case kSbc5: return {128, 2, false, 4, 4};
    case kYuv420P2: case kYuv420: return {12, 3, false};  // with its share of the other planes
    case kYuv422: return {16, 3, false};
    case kP4: return {4, 4, true};
    case kP8: return {8, 4, true};
    case kU888: return {24, 3, true};
    case kS888: return {24, 3, false};
    default:
        throw GpuUnknown("a texture of format " + hex(format));
    }
}

bool planar(std::uint32_t format) { return format == kYuv420 || format == kYuv420P2; }
bool yuv(std::uint32_t format) { return planar(format) || format == kYuv422; }
bool pvrt(std::uint32_t format) { return format >= kPvrt2 && format <= kPvrtII4; }
bool blocky(std::uint32_t format) { return pvrt(format) || (format >= kBc1 && format <= kSbc5); }
bool words_of_32(std::uint32_t format) {
    return format == kF32 || format == kF32M || format == kX8U24 || format == kU32 || format == kS32 || format == kF32F32 || format == kU32U32;
}

struct Shape {
    Layout layout;
    std::uint32_t format, swizzle, at, palette;
    unsigned width, height, stride;  // stride in pixels, or in blocks
    unsigned pot_width, pot_height;  // what the places in memory are counted in: powers of 2 that hold the picture
    unsigned bits, channels, wide, high;
    unsigned gamma;       // which channels are turned from sRGB: 0 none, 1 red or red, green and blue, 3 red and green
    bool normalize;       // whole numbers are read as 0 to 1 (or -1 to 1), else as they are
    bool cube, bordered;
    bool tight;           // made with a count of no copies at all: nothing is padded out to powers of 2
    std::size_t size;     // of the pixels of one level of one face
    std::size_t step;     // from one level to the next
    unsigned levels;      // the picture itself and its smaller copies
};

unsigned blocks_of(unsigned pixels, unsigned each) { return (pixels + each - 1) / each; }

// The pixel, or the block, that lies x blocks across and y down.
std::size_t place(const Shape& s, unsigned x, unsigned y) {
    switch (s.layout) {
    case Layout::Swizzled:
        return swizzled(x, y, std::max(s.pot_width / s.wide, 1u), std::max(s.pot_height / s.high, 1u));
    case Layout::Tiled:
        return (std::size_t{x / 32} + std::size_t{y / 32} * ((s.width + 31) / 32)) * 1024 + (y % 32) * 32 + x % 32;
    default:
        return std::size_t{y} * s.stride + x;
    }
}

std::uint32_t rgba(unsigned r, unsigned g, unsigned b, unsigned a) { return r | g << 8 | b << 16 | a << 24; }
unsigned wider(unsigned value, unsigned bits) {  // to 8 bits
    return bits == 1   ? value * 255
           : bits == 2 ? value * 85
           : bits == 3 ? value << 5 | value << 2 | value >> 1
           : bits == 4 ? value * 17
           : bits == 5 ? value << 3 | value >> 2
                       : value << 2 | value >> 4;
}

// Four channels, the lowest first, as the swizzle orders them.
std::uint32_t four(std::uint32_t swizzle, const unsigned (&c)[4]) {
    switch (swizzle) {
    case 0:
        return rgba(c[0], c[1], c[2], c[3]);
    case 1:
        return rgba(c[2], c[1], c[0], c[3]);
    case 2:
        return rgba(c[3], c[2], c[1], c[0]);
    case 3:
        return rgba(c[1], c[2], c[3], c[0]);
    case 4:
        return rgba(c[0], c[1], c[2], 255);
    case 5:
        return rgba(c[2], c[1], c[0], 255);
    case 6:
        return rgba(c[3], c[2], c[1], 255);
    default:
        return rgba(c[1], c[2], c[3], 255);
    }
}

std::uint32_t colour(std::uint32_t format, std::uint32_t swizzle, std::uint32_t raw) {
    switch (format) {
    case kU8888:
        return four(swizzle, {raw & 255, raw >> 8 & 255, raw >> 16 & 255, raw >> 24});
    case kU4444:
        return four(swizzle, {wider(raw & 15, 4), wider(raw >> 4 & 15, 4), wider(raw >> 8 & 15, 4), wider(raw >> 12 & 15, 4)});
    case kU1555:
        if (swizzle == 2 || swizzle == 3 || swizzle > 5)  // the single bit is the lowest one
            return four(swizzle, {wider(raw & 1, 1), wider(raw >> 1 & 31, 5), wider(raw >> 6 & 31, 5), wider(raw >> 11 & 31, 5)});
        return four(swizzle, {wider(raw & 31, 5), wider(raw >> 5 & 31, 5), wider(raw >> 10 & 31, 5), wider(raw >> 15 & 1, 1)});
    case kU565:
        return four(swizzle == 0 ? 4 : 5, {wider(raw & 31, 5), wider(raw >> 5 & 63, 6), wider(raw >> 11 & 31, 5), 255});
    case kU888:
        return four(swizzle == 0 ? 4 : 5, {raw & 255, raw >> 8 & 255, raw >> 16 & 255, 255});
    case kU8332:  // alpha, red, green, blue from the top: its only order
        return four(1, {wider(raw & 3, 2), wider(raw >> 2 & 7, 3), wider(raw >> 5 & 7, 3), raw >> 8 & 255});
    case kU8: {
        const unsigned v = raw & 255;
        switch (swizzle) {
        case 0:
        case 1:
            return rgba(v, 0, 0, 0);
        case 2:
            return rgba(v, 255, 255, 255);
        case 3:
            return rgba(v, v, v, v);
        case 4:
            return rgba(v, v, v, 0);
        case 5:
            return rgba(v, v, v, 255);
        case 6:
            return rgba(0, 0, 0, v);
        default:
            return rgba(255, 255, 255, v);
        }
    }
    case kBc1:
    case kBc2:
    case kBc3:
    case kPvrt2:
    case kPvrt4:
    case kPvrtII2:
    case kPvrtII4:  // taken apart already; only the alpha can be left out
        return swizzle == 4 ? raw | 0xFF00'0000 : raw;
    case kUbc4:
        return colour(kU8, swizzle, raw);
    case kUbc5:
        return colour(kU8U8, swizzle, raw);
    default: {  // kU8U8
        const unsigned r = raw & 255, g = raw >> 8 & 255;
        switch (swizzle) {
        case 0:
        case 1:
            return rgba(r, g, 0, 0);
        case 2:
            return rgba(r, r, r, g);
        case 3:
            return rgba(g, g, g, r);
        case 4:
            return rgba(r, g, r, g);
        case 5:
            return rgba(g, r, 0, 0);
        default:
            throw GpuUnknown("the order " + std::to_string(swizzle) + " of a texture's two channels");
        }
    }
    }
}

std::uint32_t little(const std::uint8_t* b, unsigned bytes) {
    std::uint32_t v = 0;
    for (unsigned n = 0; n < bytes; n++)
        v |= static_cast<std::uint32_t>(b[n]) << (8 * n);
    return v;
}

// The values as the swizzle places them in red, green, blue and alpha. one: a value of 1.
std::array<float, 4> arranged(unsigned channels, std::uint32_t swizzle, const float (&c)[4], float one) {
    const float x = c[0], y = c[1];
    switch (channels) {
    case 1:
        switch (swizzle) {
        case 0:
        case 1:
            return {x, 0, 0, 0};
        case 2:
            return {x, one, one, one};
        case 3:
            return {x, x, x, x};
        case 4:
            return {x, x, x, 0};
        case 5:
            return {x, x, x, one};
        case 6:
            return {0, 0, 0, x};
        default:
            return {one, one, one, x};
        }
    case 2:
        switch (swizzle) {
        case 0:
        case 1:
            return {x, y, 0, 0};
        case 2:
            return {x, x, x, y};
        case 3:
            return {y, y, y, x};
        case 4:
            return {x, y, x, y};
        default:
            return {y, x, 0, 0};
        }
    case 3:
        return swizzle == 0 ? std::array<float, 4>{c[0], c[1], c[2], one} : std::array<float, 4>{c[2], c[1], c[0], one};
    default: {
        static constexpr std::uint8_t kOrder[4][4] = {{0, 1, 2, 3}, {2, 1, 0, 3}, {3, 2, 1, 0}, {1, 2, 3, 0}};
        const std::uint8_t* const o = kOrder[swizzle & 3];
        return {c[o[0]], c[o[1]], c[o[2]], swizzle > 3 ? one : c[o[3]]};
    }
    }
}

// In 64 bits, so that the last place of the C library's power, which is not the same on every
// processor, does not show.
float from_srgb(float v) { return v <= 0.04045f ? v / 12.92f : static_cast<float>(std::pow((static_cast<double>(v) + 0.055) / 1.055, 2.4)); }

float as_half(float v) { return from_half(to_half(v)); }

float signed_value(std::uint32_t v, unsigned bits) {
    const int n = static_cast<int>(v & ((1u << bits) - 1));
    return static_cast<float>(n < 1 << (bits - 1) ? n : n - (1 << bits));
}
// Five bits with a sign as eight: the four below it are repeated.
float signed_five(std::uint32_t v) { return signed_value((v & 16) << 3 | (v & 15) << 3 | (v & 15) >> 1, 8); }

// An unsigned float of 5 bits of exponent and the rest of mantissa
float small_float(std::uint32_t v, unsigned mantissa) {
    const std::uint32_t e = v >> mantissa & 31, m = v & ((1u << mantissa) - 1);
    const float part = static_cast<float>(m) / static_cast<float>(1u << mantissa);
    if (e == 31)
        return std::bit_cast<float>(0x7F80'0000 | m << (23 - mantissa));
    return e ? std::ldexp(1.0f + part, static_cast<int>(e) - 15) : std::ldexp(part, -14);
}

// The values that one pixel holds, the one in its lowest bits first, as Texture::floats has them.
// from: its bytes (for P4, its 4 bits).
void values_of(const Shape& s, const std::uint8_t* from, float (&c)[4]) {
    const std::uint32_t raw = little(from, std::min(s.bits / 8, 4u)), high = s.bits == 64 ? little(from + 4, 4) : 0;
    const auto u = [&](unsigned at, unsigned bits) { return static_cast<float>(bits < 8 ? wider(raw >> at & ((1u << bits) - 1), bits) : raw >> at & 255); };
    const auto i = [&](unsigned at) { return signed_value(raw >> at, 8); };
    const auto half = [&](unsigned k) { return little(from + 2 * k, 2); };
    switch (s.format) {
    case kU8:
        c[0] = u(0, 8);
        break;
    case kS8:
        c[0] = i(0);
        break;
    case kU4444:
        for (unsigned k = 0; k < 4; k++)
            c[k] = u(4 * k, 4);
        break;
    case kU8332:  // to the order of a four channel format in ARGB
        c[0] = u(0, 2), c[1] = u(2, 3), c[2] = u(5, 3), c[3] = u(8, 8);
        break;
    case kU1555:
        if (s.swizzle == 2 || s.swizzle == 3 || s.swizzle > 5)
            c[0] = u(0, 1), c[1] = u(1, 5), c[2] = u(6, 5), c[3] = u(11, 5);
        else
            c[0] = u(0, 5), c[1] = u(5, 5), c[2] = u(10, 5), c[3] = u(15, 1);
        break;
    case kU565:
        c[0] = u(0, 5), c[1] = u(5, 6), c[2] = u(11, 5);
        break;
    case kS5S5U6:
        if (s.swizzle == 0)
            c[0] = signed_five(raw), c[1] = signed_five(raw >> 5), c[2] = u(10, 6);
        else
            c[0] = u(0, 6), c[1] = signed_five(raw >> 6), c[2] = signed_five(raw >> 11);
        break;
    case kU8U8:
    case kU888:
    case kU8888:
    case kP4:
    case kP8:  // for these two: an entry of the palette
        for (unsigned k = 0; k < (s.format == kU8U8 ? 2u : s.format == kU888 ? 3u : 4u); k++)
            c[k] = u(8 * k, 8);
        break;
    case kS8S8:
    case kS888:
    case kS8888:
        for (unsigned k = 0; k < (s.format == kS8S8 ? 2u : s.format == kS888 ? 3u : 4u); k++)
            c[k] = i(8 * k);
        break;
    case kU16:
    case kU16U16:
    case kU16x4:
        for (unsigned k = 0; k < s.bits / 16; k++)
            c[k] = static_cast<float>(half(k));
        break;
    case kS16:
    case kS16S16:
    case kS16x4:
        for (unsigned k = 0; k < s.bits / 16; k++)
            c[k] = signed_value(half(k), 16);
        break;
    case kF16:
    case kF16F16:
    case kF16x4:
        for (unsigned k = 0; k < s.bits / 16; k++)
            c[k] = std::copysign(small_float(half(k) & 0x7FFF, 10), half(k) & 0x8000 ? -1.0f : 1.0f);
        break;
    case kU2101010:  // always 0 to 1, as 16-bit floats
    case kF101010: {
        const bool low = s.swizzle == 2 || s.swizzle == 3 || s.swizzle > 5;  // the two bits are the lowest ones
        for (unsigned k = 0; k < 3; k++) {
            const std::uint32_t v = raw >> (10 * k + (low ? 2 : 0)) & 1023;
            c[k + (low ? 1 : 0)] = s.format == kU2101010 ? as_half(static_cast<float>(v) / 1023.0f) : small_float(v, 5);
        }
        c[low ? 0 : 3] = as_half(static_cast<float>(low ? raw & 3 : raw >> 30) / 3.0f);
        break;
    }
    case kF32:
        c[0] = std::bit_cast<float>(raw);
        break;
    case kF32M:  // without its sign
        c[0] = std::bit_cast<float>(raw & 0x7FFF'FFFF);
        break;
    case kF32F32:
    case kU32U32:  // the bits, whatever they are
        c[0] = std::bit_cast<float>(raw);
        c[1] = std::bit_cast<float>(high);
        break;
    case kU32:
    case kS32:
        c[0] = std::bit_cast<float>(raw);
        break;
    case kX8U24:  // the depth is all there is to read, below 1 always; the other 8 bits are ignored
        c[0] = static_cast<float>(s.swizzle == 0 ? raw & 0xFF'FFFF : raw >> 8) * (s.normalize ? 0x1p-24f : 1.0f);
        break;
    case kX8S8S8U8:
        if (s.swizzle == 0)
            c[0] = u(0, 8), c[1] = i(8), c[2] = i(16);
        else
            c[0] = i(0), c[1] = i(8), c[2] = u(16, 8);
        break;
    case kSe5M999:  // one exponent for three mantissas
        for (unsigned k = 0; k < 3; k++)
            c[k] = std::ldexp(static_cast<float>(raw >> (9 * k) & 511), static_cast<int>(raw >> 27) - 24);
        break;
    case kF11F11F10:
        if (s.swizzle == 0)
            c[0] = small_float(raw & 2047, 6), c[1] = small_float(raw >> 11 & 2047, 6), c[2] = small_float(raw >> 22, 5);
        else
            c[0] = small_float(raw & 1023, 5), c[1] = small_float(raw >> 10 & 2047, 6), c[2] = small_float(raw >> 21, 6);
        break;
    default:
        throw GpuUnknown("a texture of format " + hex(s.format));
    }
}

// What a value of 1 is stored as in the channels of a format, in the order of memory. All 1 for
// what is not mixed as whole numbers.
std::array<float, 4> largest_of(const Shape& s) {
    constexpr float kPlain = 255.0f, kSigned = 127.0f;
    if (s.gamma)
        return {1, 1, 1, 1};
    switch (s.format) {
    case kS8: case kS8S8: case kS888: case kS8888: case kSbc4: case kSbc5:
        return {kSigned, kSigned, kSigned, kSigned};
    case kU16: case kU16U16: case kU16x4:
        return {65535.0f, 65535.0f, 65535.0f, 65535.0f};
    case kS16: case kS16S16: case kS16x4:
        return {32767.0f, 32767.0f, 32767.0f, 32767.0f};
    case kS5S5U6:
        return s.swizzle == 0 ? std::array{kSigned, kSigned, kPlain, kPlain} : std::array{kPlain, kSigned, kSigned, kPlain};
    case kX8S8S8U8:
        return s.swizzle == 0 ? std::array{kPlain, kSigned, kSigned, kPlain} : std::array{kSigned, kSigned, kPlain, kPlain};
    case kF16: case kF16F16: case kF16x4: case kU2101010: case kF101010: case kSe5M999: case kF11F11F10:
        return {1, 1, 1, 1};
    default:
        return words_of_32(s.format) ? std::array{1.0f, 1.0f, 1.0f, 1.0f} : std::array{kPlain, kPlain, kPlain, kPlain};
    }
}

// In red, green, blue and alpha. Where the format has nothing, it is 0 or what stands for 1.
std::array<float, 4> in_order(const Shape& s, const float (&c)[4], float one) {
    if (s.format == kX8U24)
        return {c[0], 0, 0, 0};
    return arranged(s.format == kU8332 ? 4 : s.channels, s.format == kU8332 ? 1 : s.swizzle, c, one);
}

// The finished pixel of values that are in the order of memory
std::array<float, 4> finished(const Shape& s, float (&c)[4]) {
    if (s.gamma) {  // all four are 16-bit floats, the alpha as well
        const bool few = s.channels < 3;
        for (float& v : c)
            v /= 255.0f;
        if (few)
            c[0] = from_srgb(c[0]), c[1] = s.gamma == 3 ? from_srgb(c[1]) : c[1];
        std::array<float, 4> out = in_order(s, c, 1.0f);
        for (unsigned n = 0; n < 4; n++)
            out[n] = as_half(few || n == 3 ? out[n] : from_srgb(out[n]));
        return out;
    }
    // What stands for 1 is the largest number of the format.
    const float one = s.format == kU32 || s.format == kU32U32 ? std::bit_cast<float>(~0u) : s.format == kS32 ? std::bit_cast<float>(0x7FFF'FFFFu) : largest_of(s)[3];
    return in_order(s, c, one);
}

// What the queries get, and what the texture is as stored.
void describe(const Shape& s, Texture& t) {
    using Share = Texture::Share;
    if (s.format == kX8U24) {
        t.for_four = t.for_fewer = {{1, {0}}, {2, {0, 1}}};
    } else if (s.channels == 1) {
        t.for_fewer = {{1, {static_cast<std::uint8_t>(s.swizzle >= 6 ? 3 : 0)}}, {2, {0, 3}}};
        if (s.swizzle == 0)
            t.for_four = t.for_fewer;
    } else if (s.channels == 2) {
        const Share two{2, {0, static_cast<std::uint8_t>(s.swizzle == 2 || s.swizzle == 3 ? 3 : 1)}};
        t.for_fewer = {two, two};
        if (s.swizzle == 0)
            t.for_four = t.for_fewer;
    }
    unsigned bits = 8;
    Texture::Raw raw = Texture::Raw::Byte;
    switch (s.format) {
    case kU8: case kU8U8: case kU888: case kU8888:
        raw = s.normalize ? Texture::Raw::Byte : Texture::Raw::Unsigned;
        break;
    case kS8: case kS8S8: case kS888: case kS8888:
        raw = Texture::Raw::Signed;
        break;
    case kU16: case kU16U16: case kU16x4:
        raw = Texture::Raw::Unsigned, bits = 16;
        break;
    case kS16: case kS16S16: case kS16x4:
        raw = Texture::Raw::Signed, bits = 16;
        break;
    case kF16: case kF16F16: case kF16x4:
        raw = Texture::Raw::Half, bits = 16;
        break;
    case kF32: case kF32M: case kU32: case kS32: case kF32F32: case kU32U32:
        raw = Texture::Raw::Word, bits = 32;
        break;
    case kX8U24:
        raw = Texture::Raw::Unsigned, bits = 32;
        break;
    default:
        break;  // taken apart into bytes, which is what they are given as
    }
    const std::array<float, 4> each = largest_of(s);
    t.kind = words_of_32(s.format) ? Texture::Kind::Words : each[3] == 1.0f ? Texture::Kind::Halves : Texture::Kind::Whole;
    t.most = {1, 1, 1, 1};
    if (s.normalize && t.kind == Texture::Kind::Whole) {
        t.most = in_order(s, {each[0], each[1], each[2], each[3]}, each[3]);
        for (float& most : t.most)
            most = most == 0.0f ? each[3] : most;
    }
    if (raw != Texture::Raw::Byte && s.gamma)
        raw = Texture::Raw::None;
    t.raw = raw;
    t.raw_bits = static_cast<std::uint8_t>(bits);
    t.raw_scale = !s.normalize || raw == Texture::Raw::Word || raw == Texture::Raw::Half ? 1.0f
                  : s.format == kX8U24 ? 0x1p24f
                                       : static_cast<float>((1u << (raw == Texture::Raw::Signed ? bits - 1 : bits)) - 1);
}

// Addressing modes 4 to 7 are for textures that bring a border: 4 and 6 leave it out.
Texture::Outside outside(std::uint32_t mode) {
    static constexpr Texture::Outside kOf[8] = {Texture::Outside::Repeat, Texture::Outside::Mirror,     Texture::Outside::Clamp,
                                                Texture::Outside::MirrorOnce, Texture::Outside::Repeat, Texture::Outside::FullBorder,
                                                Texture::Outside::Clamp,  Texture::Outside::HalfBorder};
    return kOf[mode];
}

// How long its lines are and how much memory one level takes
void measure(Shape& s) {
    const unsigned across = blocks_of(s.width, s.wide), down = blocks_of(s.height, s.high);
    const auto bytes = [&](std::size_t places) { return (places * s.bits + 7) / 8; };
    if (s.layout == Layout::Swizzled) {
        unsigned a = std::max(s.pot_width / s.wide, 1u), d = std::max(s.pot_height / s.high, 1u);
        if (s.format == kP4)  // at least a square of 4 x 4
            a = std::max(a, 4u), d = std::max(d, 4u);
        s.size = s.step = bytes(std::size_t{a} * d);
    } else if (s.layout == Layout::Tiled) {
        s.size = bytes(std::size_t{(across + 31) / 32} * ((down + 31) / 32) * 1024);
        s.step = bytes(std::size_t{s.pot_width} * s.pot_height);
    } else {
        if (s.layout == Layout::Linear)
            s.stride = s.wide > 1 ? across : (across + 7) & ~7u;
        s.size = bytes(std::size_t{s.stride} * down);
        s.step = bytes(std::size_t{std::max(s.pot_width, 8u)} * s.pot_height);
    }
}

Shape shape_of(const TextureWords& w) {
    Shape s{};
    const std::uint32_t type = w[1] >> 29;
    if (type == 1)
        throw GpuUnknown("a texture of type 1");
    s.layout = type == 3 ? Layout::Linear : type == 4 ? Layout::Tiled : type == 6 ? Layout::Strided : Layout::Swizzled;
    s.cube = type == 2 || type == 7;
    s.format = (w[1] >> 24 & 0x1F) | (w[0] & 0x8000'0000 ? 0x80 : 0);
    s.swizzle = w[3] >> 28 & 7;
    s.at = w[2] & ~3u;
    s.palette = (w[3] & 0x03FF'FFFF) << 6;
    s.width = type == 0 || type == 2 ? 1u << (w[1] >> 16 & 15) : (w[1] >> 12 & 0xFFF) + 1;
    s.height = type == 0 || type == 2 ? 1u << (w[1] & 15) : (w[1] & 0xFFF) + 1;
    s.pot_width = std::bit_ceil(s.width);
    s.pot_height = std::bit_ceil(s.height);
    const Info info = info_of(s.format);
    s.bits = info.bits;
    s.channels = info.channels;
    s.wide = info.wide;
    s.high = info.high;
    const std::string what = "a texture of format " + hex(s.format);
    const bool colour_blocks = pvrt(s.format) || (s.format >= kBc1 && s.format <= kBc3);
    const std::uint32_t orders = s.format == kX8U24 || s.channels == 3 ? 2 : s.channels == 2 ? 6 : 8;
    const bool order = s.format == kU8332   ? s.swizzle == 0
                       : colour_blocks      ? s.swizzle == 0 || s.swizzle == 4
                       : planar(s.format)   ? s.swizzle < 4
                       : s.format == kYuv422 ? true
                                             : s.swizzle < orders;
    if (!order)
        throw GpuUnknown(what + " in the order " + std::to_string(s.swizzle));
    s.gamma = w[0] >> 27 & 3;
    if (s.gamma == 2 || (s.gamma && !info.gamma) || (s.gamma == 3 && s.channels != 2))
        throw GpuUnknown(what + " with the gamma mode " + std::to_string(s.gamma));
    s.normalize = w[3] >> 31 || s.gamma;

    // UBC1 to UBC3 are read line by line too, which the library does not make.
    if ((blocky(s.format) && !(s.format >= kBc1 && s.format <= kBc3) && s.layout != Layout::Swizzled) || (planar(s.format) && s.layout != Layout::Linear) ||
        (s.format == kYuv422 && s.layout == Layout::Swizzled) || (s.cube && yuv(s.format)) || (s.bits == 24 && s.layout == Layout::Strided))
        throw GpuUnknown(what + " in a texture of type " + std::to_string(type));
    const unsigned copies = w[0] >> 17 & 15;
    s.tight = s.layout == Layout::Strided || copies == 15;  // 15: made with a count of none at all
    // (three planes without a count of copies: the library takes whole 16s of width)
    if (yuv(s.format) && (s.width % (s.format == kYuv420 && s.tight ? 16 : 2) || (planar(s.format) && s.height % 2) || (s.format == kYuv420 && s.width < 16)))
        throw GpuUnknown(what + " of " + std::to_string(s.width) + " x " + std::to_string(s.height));

    const std::uint32_t mode_u = w[0] >> 6 & 7, mode_v = w[0] >> 3 & 7;
    s.bordered = s.layout != Layout::Strided && (mode_u >= 4 || mode_v >= 4);
    if (s.bordered && (mode_u < 4 || mode_v < 4 || (type != 0 && type != 5) || yuv(s.format) || blocky(s.format) || s.format == kP4 || s.format == kP8 ||
                       !std::has_single_bit(s.width) || !std::has_single_bit(s.height)))
        throw GpuUnknown(what + " of type " + std::to_string(type) + " with a border");
    if (s.cube && (mode_u != 2 || mode_v != 2))
        throw GpuUnknown("a cube map that does not clamp");

    s.levels = s.tight ? 1 : copies + 1;
    if (s.levels > 1) {
        if (s.levels > static_cast<unsigned>(std::bit_width(std::max(s.width, s.height))))
            throw GpuUnknown("a texture with more copies of itself than it has sizes");
        if (planar(s.format) && s.pot_width >> (s.levels - 1) < 16)
            throw GpuUnknown(what + " with copies of less than 16 pixels in a line");
        if (s.layout == Layout::Tiled && std::min(s.width, s.height) >> (s.levels - 1) < 32)
            throw GpuUnknown("a tiled texture with copies smaller than a tile");
    }
    if (s.layout == Layout::Strided)
        s.stride = (((w[0] >> 9 & 7) | (w[0] >> 14 & 0x1FF8) | (w[0] & 6) << 12) + 1) * 32 / s.bits;
    measure(s);
    return s;
}

// The next smaller copy, which lies s.step further on
Shape halved(Shape s) {
    s.width = std::max(s.width / 2, 1u);
    s.height = std::max(s.height / 2, 1u);
    s.pot_width = std::max(s.pot_width / 2, 1u);
    s.pot_height = std::max(s.pot_height / 2, 1u);
    measure(s);
    return s;
}

// From one face of a cube map to the next: room for every copy down to 1 x 1, whether it has
// them or not (none: with a count of none at all), rounded up to 2 KiB for the larger ones.
std::size_t face_step(const Shape& s) {
    if (s.tight)
        return (s.size + 3) & ~std::size_t{3};
    std::size_t all = 0;
    for (Shape level = s;; level = halved(level)) {
        all += level.step;
        if (level.width == 1 && level.height == 1)
            break;
    }
    const unsigned least = blocky(s.format) || s.bits == 8 ? 32 : s.bits == 16 || s.bits == 32 ? 16 : s.bits == 64 ? 8 : 0;
    const std::size_t to = least && std::min(s.width, s.height) >= least ? 2048 : 4;
    return (all + to - 1) / to * to;
}

// Where the planes of a texture in Y, Cb and Cr lie, or those of one of its copies. With a count
// of copies they are spaced as for the powers of 2 that hold the picture; each plane's lines are
// whole groups of 8.
struct Planes {
    std::size_t luma_stride, chroma_stride, first, second, end;
};
Planes planes_of(const Shape& s) {
    Planes p{};
    p.luma_stride = (s.width + 7) & ~7u;
    const unsigned across = (s.width + 1) / 2, down = (s.height + 1) / 2;
    p.chroma_stride = (across + 7) & ~7u;
    p.first = s.tight ? p.luma_stride * s.height : std::size_t{std::max(s.pot_width, 8u)} * s.pot_height;
    if (s.format == kYuv420P2) {  // Cb and Cr take turns
        p.chroma_stride *= 2;
        p.end = p.first + p.chroma_stride * down;
        return p;
    }
    p.second = p.first + (s.tight ? p.chroma_stride * down : std::size_t{std::max(s.pot_width / 2, 8u)} * (s.pot_height / 2));
    p.end = p.second + p.chroma_stride * down;
    return p;
}

// The bytes from the first level of a face to the end of its last one
std::size_t chain_bytes(const Shape& s) {
    std::size_t bytes = 0;
    Shape level = s;
    for (unsigned n = 1; n < s.levels; n++, level = halved(level))
        bytes += level.step;
    return bytes + (planar(s.format) ? planes_of(level).end : level.size);
}

// Y for every pixel, and Cb and Cr for every two or four of them.
void from_yuv(const Shape& s, const std::uint8_t* stored, const ColourWords& conversion, Texture& t) {
    const auto number = [&](unsigned n, unsigned bits) {
        const int v = static_cast<int>(conversion[n / 2] >> (n % 2 * 16) & ((1u << bits) - 1));
        return v < 1 << (bits - 1) ? v : v - (1 << bits);
    };
    FromYuv k;
    for (unsigned c = 0; c < 3; c++) {
        for (unsigned from = 0; from < 3; from++)
            k.by[c][from] = number(from * 3 + c, 12);
        k.add[c] = number(9 + c, 13) * 256;
    }
    const Planes p = planes_of(s);
    const bool turned = s.swizzle & 1;
    // Two in one plane: Y, Cr, Cb and the other Y, in the four bytes of each pair of pixels
    static constexpr std::uint8_t kAt[4][4] = {{1, 3, 2, 0}, {1, 3, 0, 2}, {0, 2, 3, 1}, {0, 2, 1, 3}};  // Y, Y, Cb, Cr
    std::vector<std::uint8_t> apart;  // a line of those, with its bytes sorted
    t.pixels.resize(std::size_t{t.width} * t.height);
    for (unsigned y = 0; y < t.height; y++) {
        std::uint32_t* const out = t.pixels.data() + std::size_t{y} * t.width;
        const std::uint8_t *const luma = stored + std::size_t{y} * p.luma_stride, *const first = stored + p.first + std::size_t{y / 2} * p.chroma_stride;
        if (s.format == kYuv420) {
            const std::uint8_t* const second = stored + p.second + std::size_t{y / 2} * p.chroma_stride;
            from_yuv_line(k, luma, turned ? second : first, turned ? first : second, 1, out, t.width);
        } else if (s.format == kYuv420P2) {  // the order "YUV" has Cr in the first byte
            from_yuv_line(k, luma, first + !turned, first + turned, 2, out, t.width);
        } else {
            const std::uint8_t* const at = kAt[s.swizzle & 3];
            const unsigned pairs = (t.width + 1) / 2;
            apart.resize(std::size_t{pairs} * 4);
            std::uint8_t *const bright = apart.data(), *const cb = bright + 2 * pairs, *const cr = cb + pairs;
            for (unsigned n = 0; n < pairs; n++) {
                const std::uint8_t* const four_bytes = stored + place(s, 2 * n, y) * 2;
                bright[2 * n] = four_bytes[at[0]];
                bright[2 * n + 1] = four_bytes[at[1]];
                cb[n] = four_bytes[at[2]];
                cr[n] = four_bytes[at[3]];
            }
            from_yuv_line(k, bright, cb, cr, 1, out, t.width);
        }
    }
}

// A level in blocks: first the values as the blocks hold them, then as the swizzle places them.
void from_blocks(const Shape& s, const std::uint8_t* stored, Texture& t) {
    const unsigned across = blocks_of(s.width, s.wide), down = blocks_of(s.height, s.high), bytes = s.bits / 8;
    const bool is_signed = s.format == kSbc4 || s.format == kSbc5;
    const bool as_bytes = !s.gamma && !is_signed;
    if (as_bytes)
        t.pixels.resize(std::size_t{t.width} * t.height);
    else
        t.floats.resize(std::size_t{t.width} * t.height);
    const auto put = [&](unsigned x, unsigned y, std::uint32_t raw) {
        if (x >= t.width || y >= t.height)
            return;
        const std::size_t to = std::size_t{y} * t.width + x;
        if (as_bytes) {
            t.pixels[to] = colour(s.format, s.swizzle, raw);
            return;
        }
        float c[4];
        for (unsigned k = 0; k < 4; k++)
            c[k] = is_signed ? signed_value(raw >> (8 * k), 8) : static_cast<float>(raw >> (8 * k) & 255);
        t.floats[to] = finished(s, c);
    };
    if (pvrt(s.format)) {
        std::vector<std::array<std::uint32_t, 2>> blocks(std::size_t{across} * down);
        for (unsigned by = 0; by < down; by++)
            for (unsigned bx = 0; bx < across; bx++) {
                const std::uint8_t* const from = stored + place(s, bx, by) * bytes;
                blocks[std::size_t{by} * across + bx] = {little(from, 4), little(from + 4, 4)};
            }
        std::vector<std::uint32_t> picture;
        texture_blocks::pvrt(s.format >= kPvrtII2, s.wide == 8, blocks, across, down, picture);
        for (unsigned y = 0; y < t.height; y++)
            for (unsigned x = 0; x < t.width; x++)
                put(x, y, picture[std::size_t{y} * across * s.wide + x]);
        return;
    }
    for (unsigned by = 0; by < down; by++)
        for (unsigned bx = 0; bx < across; bx++) {
            const std::uint8_t* const from = stored + place(s, bx, by) * bytes;
            std::uint32_t out[16] = {};
            if (s.format >= kBc1 && s.format <= kBc3) {
                texture_blocks::colours(s.format - kBc1 + 1, from, out);
            } else {  // one or two channels, each in 8 bytes
                for (unsigned k = 0; k < s.channels; k++) {
                    int values[16];
                    texture_blocks::ramp(from + 8 * k, is_signed, values);
                    for (unsigned n = 0; n < 16; n++)
                        out[n] |= static_cast<std::uint32_t>(values[n] & 255) << (8 * k);
                }
            }
            for (unsigned n = 0; n < 16; n++)
                put(bx * 4 + n % 4, by * 4 + n / 4, out[n]);
        }
}

// One level of one face, into t.pixels or, where bytes do not hold it, t.floats.
void take_apart(const Shape& s, const std::uint8_t* stored, const std::vector<std::uint8_t>& palette, const ColourWords& conversion, Texture& t) {
    // The pixels that were there stay for now: they mostly are as many, and all are written.
    t.floats.clear();
    if (yuv(s.format))
        return from_yuv(s, stored, conversion, t);
    if (blocky(s.format))
        return from_blocks(s, stored, t);
    const bool indexed = s.format == kP4 || s.format == kP8;
    const bool as_bytes = !s.gamma && (indexed || s.format == kU8 || s.format == kU4444 || s.format == kU8332 || s.format == kU1555 || s.format == kU565 ||
                                       s.format == kU8U8 || s.format == kU8888 || s.format == kU888);
    // In every layout, x and y each add their own part to the place of a pixel.
    std::vector<std::uint32_t> across(t.width);
    for (unsigned x = 0; x < t.width; x++)
        across[x] = static_cast<std::uint32_t>(place(s, x, 0));
    if (!as_bytes) {
        std::vector<std::array<float, 4>> entries;
        if (indexed) {
            Shape entry = s;
            entry.format = kU8888;
            entry.bits = 32;
            entry.channels = 4;
            entries.resize(palette.size() / 4);
            for (std::size_t n = 0; n < entries.size(); n++) {
                float c[4] = {};
                values_of(entry, palette.data() + 4 * n, c);
                entries[n] = finished(entry, c);
            }
        }
        t.floats.reserve(std::size_t{t.width} * t.height);
        for (unsigned y = 0; y < t.height; y++) {
            const std::size_t row = place(s, 0, y);
            for (unsigned x = 0; x < t.width; x++) {
                const std::size_t at = row + across[x];
                if (indexed) {
                    t.floats.push_back(entries[s.format == kP8 ? stored[at] : stored[at / 2] >> (at % 2 * 4) & 15]);
                } else {
                    float c[4] = {};
                    values_of(s, stored + at * (s.bits / 8), c);
                    t.floats.push_back(finished(s, c));
                }
            }
        }
        return;
    }
    t.pixels.resize(std::size_t{t.width} * t.height);
    std::array<std::uint32_t, 256> colours{};
    for (std::size_t n = 0; n < palette.size() / 4; n++)
        colours[n] = colour(kU8888, s.swizzle, little(palette.data() + 4 * n, 4));
    if (s.format == kU8)
        for (unsigned n = 0; n < 256; n++)
            colours[n] = colour(kU8, s.swizzle, n);
    const bool plain = s.format == kU8888 && s.swizzle == 0;
    std::uint32_t* out = t.pixels.data();
    for (unsigned y = 0; y < t.height; y++, out += t.width) {
        const std::size_t row = place(s, 0, y);
        const std::uint8_t* const line = stored + row * s.bits / 8;
        if (plain && (s.layout == Layout::Linear || s.layout == Layout::Strided)) {
            std::memcpy(out, line, std::size_t{t.width} * 4);
        } else if (plain) {
            for (unsigned x = 0; x < t.width; x++)
                std::memcpy(out + x, line + std::size_t{across[x]} * 4, 4);
        } else if (s.format == kP8 || s.format == kU8) {
            for (unsigned x = 0; x < t.width; x++)
                out[x] = colours[line[across[x]]];
        } else if (s.format == kP4) {
            for (unsigned x = 0; x < t.width; x++) {
                const std::size_t at = row + across[x];
                out[x] = colours[stored[at / 2] >> (at % 2 * 4) & 15];
            }
        } else {
            for (unsigned x = 0; x < t.width; x++)
                out[x] = colour(s.format, s.swizzle, little(line + std::size_t{across[x]} * (s.bits / 8), s.bits / 8));
        }
    }
}

// A level with its border of one pixel. The border comes before the pixels of all levels: the
// corners of 13 sizes from 1 x 1 to 4096 x 4096 (upper left and right, lower left and right),
// then the edges of each size from 1 up to the largest (below, left, right, above), all as if
// the picture were square.
void with_rim(const Shape& s, const std::uint8_t* border, const std::uint8_t* stored, const ColourWords& conversion, Texture& t) {
    const unsigned w = s.width, h = s.height, side = std::max(w, h), bytes = s.bits / 8;
    std::vector<std::uint8_t> padded(std::size_t{w + 2} * (h + 2) * bytes);
    const auto copy = [&](unsigned x, unsigned y, const std::uint8_t* from) {
        std::memcpy(padded.data() + (std::size_t{y} * (w + 2) + x) * bytes, from, bytes);
    };
    const std::uint8_t* const corners = border + std::size_t{4} * static_cast<unsigned>(std::countr_zero(side)) * bytes;
    const std::uint8_t* const edges = border + (std::size_t{52} + 4 * (side - 1)) * bytes;
    copy(0, 0, corners);
    copy(w + 1, 0, corners + bytes);
    copy(0, h + 1, corners + 2 * bytes);
    copy(w + 1, h + 1, corners + 3 * bytes);
    for (unsigned x = 0; x < w; x++) {
        copy(x + 1, h + 1, edges + std::size_t{x} * bytes);
        copy(x + 1, 0, edges + (std::size_t{3} * side + x) * bytes);
    }
    for (unsigned y = 0; y < h; y++) {
        copy(0, y + 1, edges + (std::size_t{side} + y) * bytes);
        copy(w + 1, y + 1, edges + (std::size_t{2} * side + y) * bytes);
        for (unsigned x = 0; x < w; x++)
            copy(x + 1, y + 1, stored + place(s, x, y) * bytes);
    }
    Shape lines = s;
    lines.layout = Layout::Linear;
    lines.width = lines.stride = w + 2;
    lines.height = h + 2;
    t.rim.resize(1);
    t.rim[0].width = lines.width;
    t.rim[0].height = lines.height;
    take_apart(lines, padded.data(), {}, conversion, t.rim[0]);
}

int inside(int at, int size, Texture::Outside mode) {
    switch (mode) {
    case Texture::Outside::Repeat:
        at %= size;
        return at < 0 ? at + size : at;
    case Texture::Outside::Mirror:
        at %= 2 * size;
        at = at < 0 ? at + 2 * size : at;
        return at < size ? at : 2 * size - 1 - at;
    case Texture::Outside::MirrorOnce:
        at = at < 0 ? -1 - at : at;
        break;
    case Texture::Outside::FullBorder:
    case Texture::Outside::HalfBorder:  // the border is one pixel further out on both sides
        return std::clamp(at, -1, size);
    case Texture::Outside::Clamp:
        break;
    }
    return std::clamp(at, 0, size - 1);
}

// Far enough out for every texture, near enough for an int; not a number is 0.
float held(float v) { return v > -1e6f ? (v < 1e6f ? v : 1e6f) : (v <= -1e6f ? -1e6f : 0.0f); }
}  // namespace

namespace {
// A value to so many bits below the first one of a larger value, or of its own; the rest is cut off
float cut(float value, float larger, unsigned bits) {
    const std::uint32_t v = std::bit_cast<std::uint32_t>(value);
    const std::uint32_t lower = (std::bit_cast<std::uint32_t>(larger) >> 23 & 255) - (v >> 23 & 255);
    return lower > bits ? 0.0f : std::bit_cast<float>(v & ~0u << (23 - bits + lower));
}
// How far one place is from another: 13 bits of both, and one more where the smaller ends
float way(float from, float to) {
    from = cut(from, from, 13), to = cut(to, to, 13);
    return std::fabs(to) >= std::fabs(from) ? to - cut(from, to, 14) : cut(to, from, 14) - from;
}
}  // namespace

float Texture::level_between(const float (&across)[3], const float (&down)[3]) const {
    return level(way(across[0], across[1]), way(down[0], down[1]), way(across[0], across[2]), way(down[0], down[2]));
}

float Texture::level(float u_across, float v_across, float u_down, float v_down) const {
    const float w = static_cast<float>(width), h = static_cast<float>(height);
    // The length of a way is its longer part and half the other one. A logarithm in a straight
    // line from each power of 2 to the next, which is how a float has it, in steps of 1/64.
    const auto length = [](float a, float b) {
        a = std::fabs(a), b = std::fabs(b);
        const float longer = std::max(a, b);
        return longer + cut(std::min(a, b) * 0.5f, longer, 10);
    };
    const float across = length(u_across * w, v_across * h), down = length(u_down * w, v_down * h), longest = std::max(across, down);
    const std::int32_t steps = longest > 0.0f ? (std::bit_cast<std::int32_t>(longest) - 0x3F80'0000) >> 17 : -127 * 64;  // not a number is not large
    return static_cast<float>(steps) / 64.0f + bias;
}

// The nearest level is the one below, unlike that of a level which the slopes give.
float Texture::given_level(float level) const { return mixes ? std::floor(level * 64.0f) / 64.0f + bias : std::floor(level + bias); }

namespace {
// Between two values, so many of 64 steps from the first to the second
std::uint32_t between(std::uint32_t a, std::uint32_t b, std::uint32_t steps) {  // four bytes, rounded
    constexpr std::uint32_t kTwo = 0x00FF'00FF, kHalves = 0x0020'0020;
    const std::uint32_t low = (a & kTwo) * (64 - steps) + (b & kTwo) * steps + kHalves, high = (a >> 8 & kTwo) * (64 - steps) + (b >> 8 & kTwo) * steps + kHalves;
    return (low >> 6 & kTwo) | (high << 2 & ~kTwo);
}
float between_infinite(float a, float b, float w) {
    const float sum = a * (64.0f - w) + b * w;
    return std::isnan(sum) ? std::bit_cast<float>(0x7FFF'E000u) : sum;
}
float between_halves(float a, float b, std::uint32_t steps) {
    if (!steps)
        return a;
    const float w = static_cast<float>(steps), larger = std::max(std::fabs(a), std::fabs(b));
    if (!std::isfinite(a) || !std::isfinite(b))
        return between_infinite(a, b, w);
    // Both in units of the last bit of the larger one, what is below that cut off; then the sum
    // as a 16-bit float, a half rounded away from 0
    const float unit = std::max(std::bit_cast<float>(std::bit_cast<std::uint32_t>(larger) & 0x7F80'0000) * 0x1p-10f, 0x1p-24f);
    const float sum = std::trunc(a / unit) * (64.0f - w) + std::trunc(b / unit) * w;
    const float out = std::bit_cast<float>((std::bit_cast<std::uint32_t>(sum) + 0x1000) & ~0x1FFFu) * (unit / 64.0f);
    return std::fabs(out) < 0x1p-14f ? std::trunc(out * 0x1p24f + std::copysign(0.5f, out)) * 0x1p-24f : out;
}
// As soon as two levels are mixed, what is below the least number with all its bits is 0.
float whole(float v) { return std::fabs(v) < 0x1p-14f ? 0.0f : v; }
// Between those two the smaller value keeps four bits more.
float between_levels(float a, float b, std::uint32_t steps) {
    const float w = static_cast<float>(steps), larger = std::max(std::fabs(a), std::fabs(b));
    if (!std::isfinite(a) || !std::isfinite(b))
        return between_infinite(a, b, w);
    const float unit = std::max(std::bit_cast<float>(std::bit_cast<std::uint32_t>(larger) & 0x7F80'0000), 0x1p-14f) * 0x1p-14f;
    const float sum = std::trunc(a / unit) * (64.0f - w) + std::trunc(b / unit) * w;  // of 22 bits
    return whole(std::bit_cast<float>((std::bit_cast<std::uint32_t>(sum) + 0x1000) & ~0x1FFFu) * (unit / 64.0f));
}
float between(Texture::Kind kind, float a, float b, std::uint32_t steps) {
    if (kind == Texture::Kind::Halves)
        return between_halves(a, b, steps);
    return std::floor((a * static_cast<float>(64 - steps) + b * static_cast<float>(steps) + 32.0f) * (1.0f / 64.0f));
}

// The pixels that a place needs: one, or four and how far it is from the first to the next,
// across and down.
struct Picks {
    std::ptrdiff_t at[4];
    std::uint32_t across, down;
};
Picks picks_of(const Texture& t, float at_u, float at_v, bool smooth) {
    using Outside = Texture::Outside;
    const int w = static_cast<int>(t.width), h = static_cast<int>(t.height);
    float x = held(at_u * static_cast<float>(t.width)), y = held(at_v * static_cast<float>(t.height));
    // With a border, the pixels are those of the picture that has it around it.
    const std::ptrdiff_t line = t.rim.empty() ? t.width : t.rim[0].width, first = t.rim.empty() ? 0 : line + 1;
    const auto limit = [](float& value, unsigned size, Outside mode) {
        if (mode == Outside::FullBorder)
            value = std::clamp(value, -0.5f, static_cast<float>(size) + 0.5f);
        else if (mode == Outside::HalfBorder)
            value = std::clamp(value, 0.0f, static_cast<float>(size));
    };
    if (!t.rim.empty()) {
        limit(x, t.width, t.u);
        limit(y, t.height, t.v);
    }
    if (!smooth)  // half a border is none
        return {{first + inside(static_cast<int>(std::floor(y)), h, t.v == Outside::HalfBorder ? Outside::Clamp : t.v) * line + inside(static_cast<int>(std::floor(x)), w, t.u == Outside::HalfBorder ? Outside::Clamp : t.u)}, 0, 0};
    const float left = std::floor(x - 0.5f), top = std::floor(y - 0.5f);
    const int x0 = static_cast<int>(left), y0 = static_cast<int>(top);
    const std::ptrdiff_t row0 = first + inside(y0, h, t.v) * line, row1 = first + inside(y0 + 1, h, t.v) * line;
    const std::ptrdiff_t xa = inside(x0, w, t.u), xb = inside(x0 + 1, w, t.u);
    return {{row0 + xa, row0 + xb, row1 + xa, row1 + xb}, static_cast<std::uint32_t>((x - 0.5f - left) * 64.0f), static_cast<std::uint32_t>((y - 0.5f - top) * 64.0f)};
}
}  // namespace

std::uint32_t Texture::bytes_at(float at_u, float at_v, bool smooth) const {
    const Picks p = picks_of(*this, at_u, at_v, smooth);
    const std::vector<std::uint32_t>& data = rim.empty() ? pixels : rim[0].pixels;
    if (!smooth)
        return data[p.at[0]];
    return between(between(data[p.at[0]], data[p.at[1]], p.across), between(data[p.at[2]], data[p.at[3]], p.across), p.down);
}

void Texture::values_at(float at_u, float at_v, bool smooth, bool all_whole, float (&out)[4]) const {
    smooth &= kind != Kind::Words;
    const Picks p = picks_of(*this, at_u, at_v, smooth);
    const std::vector<std::array<float, 4>>& data = rim.empty() ? floats : rim[0].floats;
    if (all_whole) {
        for (unsigned c = 0; c < 4; c++) {
            const auto pair = [&](unsigned n) { return whole(between_halves(whole(data[p.at[n]][c]), whole(data[p.at[n + 1]][c]), p.across)); };
            out[c] = smooth ? whole(between_halves(pair(0), pair(2), p.down)) : whole(data[p.at[0]][c]);
        }
        return;
    }
    for (unsigned c = 0; c < 4; c++)
        out[c] = !smooth ? data[p.at[0]][c]
                         : between(kind, between(kind, data[p.at[0]][c], data[p.at[1]][c], p.across), between(kind, data[p.at[2]][c], data[p.at[3]][c], p.across), p.down);
}

void Texture::sample(const float* at_u, const float* at_v, const float* levels, float (*out)[64], unsigned count) const {
    if (!sides.empty())
        throw GpuUnknown("a cube map read with two coordinates");
    sample_lanes(at_u, at_v, levels, out, count);
}

namespace {
unsigned face_of(float x, float y, float z) {
    const float ax = std::fabs(x), ay = std::fabs(y), az = std::fabs(z);
    if (ax >= ay && ax >= az)
        return x < 0.0f;
    return ay >= az ? 2 + (y < 0.0f) : 4 + (z < 0.0f);
}
// A direction, or how one changes, seen from a face: across it, down it and out of it.
void onto(unsigned face, float x, float y, float z, float& across, float& down, float& out) {
    const float side = face & 1 ? -1.0f : 1.0f;
    if (face < 2)
        across = -side * z, down = -y, out = side * x;
    else if (face < 4)
        across = x, down = side * z, out = side * y;
    else
        across = side * x, down = -y, out = side * z;
}
}  // namespace

namespace {
// Where in a face so far across it, or down it, of so far out is. The quotient has 16 bits after
// the point, the rest is cut off.
float in_face(float value, float out) { return (std::trunc(value / out * 65536.0f) * 0x1p-16f + 1.0f) * 0.5f; }
}  // namespace

void Texture::cube_place(float x, float y, float z, unsigned& face, float& u, float& v) {
    face = face_of(x, y, z);
    float across, down, most;
    onto(face, x, y, z, across, down, most);
    u = most > 0.0f ? in_face(across, most) : 0.5f;
    v = most > 0.0f ? in_face(down, most) : 0.5f;
}

float Texture::cube_level(const float (&d)[3], const float (&across)[3], const float (&down)[3]) const {
    // The ways count as they are, seen from the face: whoever gives them has done the division.
    const unsigned n = face_of(d[0], d[1], d[2]);
    float s[2], t[2], out;
    onto(n, across[0], across[1], across[2], s[0], t[0], out);
    onto(n, down[0], down[1], down[2], s[1], t[1], out);
    return face(n).level(s[0], t[0], s[1], t[1]);
}

float Texture::cube_level_between(const float (&d)[3], const float (&beside)[3], const float (&below)[3]) const {
    // All on the face that the first one points at, even where the others point at another one
    const unsigned n = face_of(d[0], d[1], d[2]);
    const auto place = [n](const float (&v)[3]) {
        float across, down, out;
        onto(n, v[0], v[1], v[2], across, down, out);
        return std::array{in_face(across, out), in_face(down, out)};
    };
    const auto a = place(d), b = place(beside), c = place(below);
    return face(n).level_between({a[0], b[0], c[0]}, {a[1], b[1], c[1]});
}

namespace {
// A 16-bit float as the texture had it: what is not a number keeps its bits
std::uint32_t as_stored(float value) {
    const std::uint32_t bits = std::bit_cast<std::uint32_t>(value);
    return value == value ? to_half(value) : (bits >> 16 & 0x8000) | 0x7C00 | (bits >> 13 & 0x3FF);
}
}  // namespace

unsigned Texture::registers(As as, const Share& share, const float (*from)[64], std::uint32_t (*out)[64], unsigned count) const {
    const unsigned words = registers(as, share.count);
    if (as == As::Float) {
        for (unsigned c = 0; c < share.count; c++)
            std::memcpy(out[c], from[share.of[c]], count * 4);
        return words;
    }
    if (as == As::Half) {
        for (unsigned c = 0; c < share.count; c++) {
            std::uint32_t half[64];
            const float* const values = from[share.of[c]];
            to_halves(values, half, count);
            for (unsigned n = 0; n < count && kind == Kind::Halves; n++)
                half[n] = values[n] == values[n] ? half[n] : as_stored(values[n]);
            for (unsigned n = 0; n < count; n++)
                out[c / 2][n] = c % 2 ? out[c / 2][n] | half[n] << 16 : half[n];
        }
        return words;
    }
    if (raw == Raw::Byte) {  // the usual one
        const float whole = kind == Kind::Whole && most[3] == 1.0f ? 1.0f : 255.0f;  // as they are, or 0 to 1
        for (unsigned n = 0; n < count; n++) {
            std::uint32_t word = 0;
            for (unsigned c = 0; c < 4; c++)
                word |= static_cast<std::uint32_t>(static_cast<std::int32_t>(std::clamp(from[c][n] * whole, 0.0f, 255.0f) + 0.5f)) << (8 * c);
            out[0][n] = word;
        }
        return 1;
    }
    if (raw == Raw::None)
        throw GpuUnknown("a texture that is read as stored, in a format that has no such form");
    const unsigned wide = raw_bits, each = 32 / wide;
    const std::uint32_t all = wide == 32 ? ~0u : (1u << wide) - 1;
    for (unsigned w = 0; w < words; w++)
        std::fill_n(out[w], count, 0u);
    for (unsigned c = 0; c < share.count; c++)
        for (unsigned n = 0; n < count; n++) {
            const float value = from[share.of[c]][n];
            std::uint32_t bits;
            switch (raw) {
            case Raw::Unsigned:
            case Raw::Signed:
                bits = static_cast<std::uint32_t>(static_cast<std::int64_t>(std::llround(value * raw_scale)));
                break;
            case Raw::Half:
                bits = as_stored(value);
                break;
            default:
                bits = std::bit_cast<std::uint32_t>(value);
                break;
            }
            out[c / each][n] |= (bits & all) << (c % each * wide);
        }
    return words;
}

void Texture::sample_cube(const float* x, const float* y, const float* z, const float* levels, float (*out)[64], unsigned count) const {
    if (sides.empty())
        throw GpuUnknown("a texture of two coordinates read as a cube map");
    float one[4][64];
    for (unsigned n = 0; n < count; n++) {
        unsigned n_face;
        float at_u, at_v;
        cube_place(x[n], y[n], z[n], n_face, at_u, at_v);
        face(n_face).sample_lanes(&at_u, &at_v, levels ? &levels[n] : nullptr, one, 1);
        for (unsigned c = 0; c < 4; c++)
            out[c][n] = one[c][0];
    }
}

void Texture::sample_lanes(const float* at_u, const float* at_v, const float* levels, float (*out)[64], unsigned count) const {
    const float last = static_cast<float>(smaller.size());
    const bool mix_levels = mixes_levels();
    for (unsigned n = 0; n < count; n++) {
        if (bool smooth; n % 8 == 0 && n + 8 <= count && eight_alike(levels ? levels + n : nullptr, smooth)) {
            float eight[4][8];
            sample_eight(at_u + n, at_v + n, smooth, eight);
            for (unsigned c = 0; c < 4; c++)
                std::memcpy(&out[c][n], eight[c], sizeof eight[c]);
            n += 7;
            continue;
        }
        const bool small = levels && levels[n] >= shown_small();  // not a number is not
        const bool smooth = small ? smooth_small : smooth_large;
        const Texture *one = this, *next = nullptr;
        std::uint32_t steps = 0;  // of 64, to the next level
        if (!smaller.empty() && (small || least != 0.0f)) {
            const float at = std::min(small ? std::max(levels[n], least) : least, last), whole = std::floor(mix_levels ? at : at + 0.5f);
            const auto numbered = [&](float k) { return k < 1.0f ? this : &smaller[static_cast<std::size_t>(k) - 1]; };
            one = numbered(whole);
            steps = mix_levels ? static_cast<std::uint32_t>((at - whole) * 64.0f) : 0;
            next = steps ? numbered(whole + 1.0f) : nullptr;
        }
        float values[4], others[4];
        if (in_bytes()) {
            std::uint32_t bytes = one->bytes_at(at_u[n], at_v[n], smooth);
            if (next)
                bytes = between(bytes, next->bytes_at(at_u[n], at_v[n], smooth), steps);
            for (unsigned c = 0; c < 4; c++)
                values[c] = static_cast<float>(bytes >> (8 * c) & 255);
        } else {
            const bool all_whole = next && kind == Kind::Halves;
            one->values_at(at_u[n], at_v[n], smooth, all_whole, values);
            if (next)
                next->values_at(at_u[n], at_v[n], smooth, all_whole, others);
            for (unsigned c = 0; c < 4 && next; c++)
                values[c] = kind == Kind::Halves ? between_levels(values[c], others[c], steps) : between(kind, values[c], others[c], steps);
        }
        for (unsigned c = 0; c < 4; c++)
            out[c][n] = given(values[c], c);
    }
}

namespace {
// Where the parts of a texture are: a border, then its faces, each with its copies
struct Parts {
    unsigned faces;
    std::size_t apart, border, size, palette;
    explicit Parts(const Shape& s)
        : faces(s.cube ? 6 : 1), apart(s.cube ? face_step(s) : 0), border(s.bordered ? (std::size_t{8} * std::max(s.width, s.height) + 48) * (s.bits / 8) : 0),
          size(border + (faces - 1) * apart + chain_bytes(s)), palette(s.format == kP4 ? 64 : s.format == kP8 ? 1024 : 0) {}
};

// All about a texture but its pixels
void begin(const TextureWords& words, const Shape& s, Texture& t) {
    t.width = s.width;
    t.height = s.height;
    t.alone = s.tight;
    if (s.layout != Layout::Strided) {
        t.u = outside(words[0] >> 6 & 7);
        t.v = outside(words[0] >> 3 & 7);
        t.smooth_small = words[0] >> 10 & 1;
        t.mixes = words[0] >> 9 & 1;
        t.bias = (static_cast<float>(words[0] >> 21 & 63) - 31.0f) / 8.0f;
    } else {
        t.u = t.v = Texture::Outside::Clamp;
        t.smooth_small = words[0] >> 12 & 1;
    }
    t.smooth_large = words[0] >> 12 & 1;
    // The least level: its low two bits are in the fourth word, its high two in the address.
    t.least = s.levels > 1 ? static_cast<float>(std::min((words[3] >> 26 & 3) | (words[2] & 3) << 2, s.levels - 1)) : 0.0f;
    describe(s, t);
    if (words[0] >> 13 & 1 || (s.layout != Layout::Strided && words[0] >> 11 & 1))
        throw GpuUnknown("a texture's filter " + hex(words[0] & 0x3C00));
}
}  // namespace

std::optional<PlainPixels> plain_pixels(const TextureWords& words) {
    const Shape s = shape_of(words);
    if (s.format != kU8888 || s.swizzle || !s.normalize || s.gamma || s.cube || s.bordered || (s.layout != Layout::Linear && s.layout != Layout::Strided))
        return std::nullopt;
    Texture t;
    begin(words, s, t);  // which refuses what is not known
    return PlainPixels{s.at, s.stride, s.width, s.height};
}

template <typename Work>
bool TextureCache::Pieces::all(Work&& work) const {
    std::size_t done = 0, inside = start;
    for (const std::uint8_t* page : pages) {
        const std::size_t length = std::min<std::size_t>(size - done, GpuView::kPage - inside);
        if (!work(done, page + inside, length))
            return false;
        done += length;
        inside = 0;
    }
    return true;
}

bool TextureCache::Pieces::same(const std::vector<std::uint8_t>& as) const {
    return as.size() == size && all([&](std::size_t done, const std::uint8_t* bytes, std::size_t length) { return !std::memcmp(as.data() + done, bytes, length); });
}

void TextureCache::Pieces::read(std::vector<std::uint8_t>& to) const {
    to.resize(size);
    all([&](std::size_t done, const std::uint8_t* bytes, std::size_t length) {
        std::memcpy(to.data() + done, bytes, length);
        return true;
    });
}

const Texture& TextureCache::get(GpuView& memory, const TextureWords& words, Later* later) {
    const Shape s = shape_of(words);
    const unsigned matrix = planar(s.format) ? s.swizzle >> 1 : s.swizzle >> 2;
    const ColourWords conversion = yuv(s.format) ? conversions[matrix] : ColourWords{};
    if (yuv(s.format) && conversion == ColourWords{})
        throw GpuUnknown("a texture of Y, Cb and Cr outside a picture");
    auto found = std::find_if(kept_.begin(), kept_.end(), [&](const auto& k) { return k->words == words && k->conversion == conversion; });
    const bool known = found != kept_.end();
    const std::shared_ptr<Kept> kept = known ? *found : std::make_shared<Kept>();
    if (known && !kept->unused)
        return *kept->texture;  // already used by this scene, whose memory does not change
    const Parts parts(s);
    const auto pieces = [&](std::uint32_t at, std::size_t size) {
        Pieces out;
        out.start = at % GpuView::kPage;
        out.size = size;
        for (std::size_t done = 0; done < size; done += GpuView::kPage - (at + done) % GpuView::kPage)
            out.pages.push_back(memory.page(at + static_cast<std::uint32_t>(done)));
        return out;
    };
    Pieces stored = pieces(s.at, parts.size), palette = pieces(s.palette, parts.palette);
    const bool taken = known && kept->picture > (later ? later->drawn : 0);
    const std::vector<bool> closed = ram_gate::closed(stored.pages), palette_closed = ram_gate::closed(palette.pages);
    const auto any = [](const std::vector<bool>& of) { return std::find(of.begin(), of.end(), true) != of.end(); };
    const bool left = later && (taken || any(closed) || any(palette_closed));
    if (taken && !left && wait)
        wait(kept->picture);
    if (!known) {
        found = kept_.insert(kept_.end(), kept);
        kept->words = words;
        kept->conversion = conversion;
    }
    try {
        const auto fresh = [&] {
            begin(words, s, *kept->texture);
            kept->texture->stored = parts.size;
        };
        if (!known)
            fresh();
        if (left) {
            leave(stored, closed, *later);
            leave(palette, palette_closed, *later);
            kept->picture = later->picture;
            later->waiting.push_back({kept, std::move(stored), std::move(palette)});
        } else if (!stored.same(kept->stored) || !palette.same(kept->palette)) {
            if (kept->texture.use_count() > 1) {  // a picture that is still being drawn has the old one
                kept->texture = std::make_shared<Texture>();
                fresh();
            }
            update(*kept, stored, palette);
        }
    } catch (...) {
        kept_.erase(found);
        throw;
    }
    kept->unused = 0;
    return *kept->texture;
}

void TextureCache::leave(Pieces& pieces, const std::vector<bool>& closed, Later& later) {
    pieces.copies = std::make_unique_for_overwrite<std::uint8_t[]>(static_cast<std::size_t>(std::count(closed.begin(), closed.end(), false)) * GpuView::kPage);
    std::uint8_t* to = pieces.copies.get();
    for (std::size_t n = 0; n < closed.size(); n++) {
        std::uint8_t*& page = pieces.pages[n];
        if (closed[n]) {
            later.pages.push_back(page);
            page = ram_gate::inside(page);
        } else {
            page = static_cast<std::uint8_t*>(std::memcpy(to, page, GpuView::kPage));
            to += GpuView::kPage;
        }
    }
}

void TextureCache::Later::load() {
    // Nobody reads the pixels meanwhile: the pictures before this one that have the texture are
    // drawn, and those after it wait for their turn.
    for (const Waiting& w : waiting)
        if (!w.stored.same(w.kept->stored) || !w.palette.same(w.kept->palette))
            update(*w.kept, w.stored, w.palette);
}

std::vector<const Texture*> TextureCache::Later::loads() const {
    std::vector<const Texture*> out;
    for (const Waiting& w : waiting)
        out.push_back(w.kept->texture.get());
    return out;
}

// What changed is taken apart again in the memory it has: pictures that the GPU draws and
// then reads change with every scene.
void TextureCache::update(Kept& k, const Pieces& stored, const Pieces& palette) {
    const Shape s = shape_of(k.words);
    const Parts parts(s);
    Texture& t = *k.texture;
    static std::atomic<std::uint64_t> numbers{0};  // two threads can be here, with different textures
    t.number = ++numbers;
    try {
        stored.read(k.stored);
        palette.read(k.palette);
        // One face: its copies, each half as large as the one before
        const auto face = [&](Texture& f, std::size_t start) {
            const std::uint8_t* from = k.stored.data() + start;
            f.smaller.clear();
            f.rim.clear();
            f.smaller.reserve(s.levels - 1);
            Shape level = s;
            for (unsigned n = 0; n < s.levels; n++) {
                Texture* to = &f;
                if (n) {
                    to = &f.smaller.emplace_back();
                    to->u = f.u;
                    to->v = f.v;
                    to->kind = f.kind;
                    to->width = level.width;
                    to->height = level.height;
                }
                if (s.bordered) {  // the border lies before the pixels
                    with_rim(level, k.stored.data(), from, k.conversion, *to);
                    to->pixels.clear();
                    to->floats.clear();
                }
                take_apart(level, from, k.palette, k.conversion, *to);
                from += level.step;
                if (n + 1 < s.levels)
                    level = halved(level);
            }
        };
        t.sides.clear();
        face(t, parts.border);
        for (unsigned n = 1; n < parts.faces; n++) {
            Texture side;
            side.width = t.width;
            side.height = t.height;
            side.u = t.u;
            side.v = t.v;
            side.smooth_small = t.smooth_small;
            side.smooth_large = t.smooth_large;
            side.mixes = t.mixes;
            side.alone = t.alone;
            side.bias = t.bias;
            side.least = t.least;
            side.kind = t.kind;
            side.most = t.most;
            face(side, n * parts.apart);
            t.sides.push_back(std::move(side));
        }
    } catch (...) {
        k.stored.clear();  // like nothing that is in memory
        throw;
    }
}

std::vector<std::shared_ptr<const Texture>> TextureCache::used() const {
    std::vector<std::shared_ptr<const Texture>> out;
    for (const auto& k : kept_)
        if (!k->unused)
            out.push_back(k->texture);
    return out;
}

void TextureCache::next_scene() {
    constexpr unsigned kScenes = 120;
    for (const auto& k : kept_)
        k->unused++;
    kept_.remove_if([](const auto& k) { return k->unused > kScenes; });
}

}  // namespace vitaemu
