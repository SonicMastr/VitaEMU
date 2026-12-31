// What the graphics engine's two ways of drawing have in common: ge_draw.cpp, and ge_exact_draw.cpp
// for --psp-exact. Of the engine's own files only.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>

#include "hw/psp/ge.h"
#include "hw/psp/ge_exact.h"

namespace vitaemu::ge_draw {

struct Rect {
    int left, top, right, bottom;  // right and bottom are not in it
};

inline Rect both(const Rect& a, const Rect& b) {
    return {std::max(a.left, b.left), std::max(a.top, b.top), std::min(a.right, b.right), std::min(a.bottom, b.bottom)};
}

inline bool empty(const Rect& r) { return r.left >= r.right || r.top >= r.bottom; }

// The exact way: the pixels that a primitive may touch, and the drawing of those of them that are in
// `area`. Returns how many it covered.
Rect exact_reach(const ge::Primitive& p);
std::uint64_t exact_draw(const ge::State& s, std::uint8_t* video, const ge::Primitive& p, const Rect& area);

inline unsigned bytes_of(unsigned format) { return format == 3 ? 4 : 2; }

// What dithering adds to the pixel at (x, y).
inline std::int8_t dither_at(const ge::State& s, int x, int y) {
    const int cell = (y & 3) * 4 + (x & 3);
    return s.dither[static_cast<std::size_t>(cell)];
}

inline std::uint32_t texel(const ge::Image& image, int x, int y, bool clamp_u, bool clamp_v) {
    const int w = static_cast<int>(image.width);
    const int h = static_cast<int>(image.height);
    x = clamp_u ? std::clamp(x, 0, w - 1) : x & (w - 1);
    y = clamp_v ? std::clamp(y, 0, h - 1) : y & (h - 1);
    return image.texels[static_cast<std::size_t>(y) * w + x];
}

// Mixes two colours, `part` of 16 of the second.
inline std::uint32_t mix(std::uint32_t a, std::uint32_t b, unsigned part) {
    const std::uint32_t rb = ((a & 0x00FF00FF) * (16 - part) + (b & 0x00FF00FF) * part) >> 4;
    const std::uint32_t ga = ((a >> 8 & 0x00FF00FF) * (16 - part) + (b >> 8 & 0x00FF00FF) * part) >> 4;
    return (rb & 0x00FF00FF) | (ga & 0x00FF00FF) << 8;
}

// Tells the clock of a texel, or of the four from there on.
inline void tell(const ge::State& s, unsigned level, int x, int y, bool four) {
    const int w = static_cast<int>(s.levels[level]->width);
    const int h = static_cast<int>(s.levels[level]->height);
    const int more = four ? 1 : 0;
    for (int j = 0; j <= more; j++) {
        for (int i = 0; i <= more; i++) {
            s.clock->read(s.memory[level], level,
                          static_cast<unsigned>(s.clamp_u ? std::clamp(x + i, 0, w - 1) : (x + i) & (w - 1)),
                          static_cast<unsigned>(s.clamp_v ? std::clamp(y + j, 0, h - 1) : (y + j) & (h - 1)));
        }
    }
}

inline bool compare(unsigned func, unsigned a, unsigned b) {
    switch (func) {
    case 0: return false;
    case 1: return true;
    case 2: return a == b;
    case 3: return a != b;
    case 4: return a < b;
    case 5: return a <= b;
    case 6: return a > b;
    default: return a >= b;
    }
}

inline std::uint32_t read_raw(const std::uint8_t* at, unsigned format) {
    std::uint32_t v = 0;
    std::memcpy(&v, at, bytes_of(format));
    return v;
}

// A pixel of the frame buffer with 8 bits a channel; what has no alpha has 0.
inline std::uint32_t widen_pixel(std::uint32_t v, unsigned format) {
    std::uint32_t r;
    std::uint32_t g;
    std::uint32_t b;
    std::uint32_t a = 0;
    if (format == 3)
        return v;
    if (format == 0) {
        r = v & 31;
        g = v >> 5 & 63;
        b = v >> 11;
        r = r << 3 | r >> 2;
        g = g << 2 | g >> 4;
        b = b << 3 | b >> 2;
    } else if (format == 1) {
        r = v & 31;
        g = v >> 5 & 31;
        b = v >> 10 & 31;
        r = r << 3 | r >> 2;
        g = g << 3 | g >> 2;
        b = b << 3 | b >> 2;
        a = v >> 15 ? 255 : 0;
    } else {
        r = (v & 15) * 17;
        g = (v >> 4 & 15) * 17;
        b = (v >> 8 & 15) * 17;
        a = (v >> 12) * 17;
    }
    return r | g << 8 | b << 16 | a << 24;
}

// ... and back; the low bits go.
inline std::uint32_t pack_pixel(std::uint32_t c, unsigned format) {
    const std::uint32_t r = c & 0xFF;
    const std::uint32_t g = c >> 8 & 0xFF;
    const std::uint32_t b = c >> 16 & 0xFF;
    const std::uint32_t a = c >> 24;
    switch (format) {
    case 0: return r >> 3 | (g >> 2) << 5 | (b >> 3) << 11;
    case 1: return r >> 3 | (g >> 3) << 5 | (b >> 3) << 10 | (a >> 7) << 15;
    case 2: return r >> 4 | (g >> 4) << 4 | (b >> 4) << 8 | (a >> 4) << 12;
    default: return c;
    }
}

inline void write_raw(std::uint8_t* at, unsigned format, std::uint32_t v) { std::memcpy(at, &v, bytes_of(format)); }

inline std::uint32_t logic(unsigned op, std::uint32_t s, std::uint32_t d) {
    switch (op) {
    case 0: return 0;
    case 1: return s & d;
    case 2: return s & ~d;
    case 3: return s;
    case 4: return ~s & d;
    case 5: return d;
    case 6: return s ^ d;
    case 7: return s | d;
    case 8: return ~(s | d);
    case 9: return ~(s ^ d);
    case 10: return ~d;
    case 11: return s | ~d;
    case 12: return ~s;
    case 13: return ~s | d;
    case 14: return ~(s & d);
    default: return 0xFFFFFF;
    }
}

// ---- the arithmetic of a pixel, bit for bit that of a Vita in 56 pictures (`ge_as_on_a_vita`)

// Puts the texel `t` onto the colour `c`, which may be above 255 after it.
inline void put_texel(const ge::State& s, std::uint32_t t, int* c) {
    const int k[4] = {int(t & 0xFF), int(t >> 8 & 0xFF), int(t >> 16 & 0xFF), int(t >> 24)};
    const int twice = s.doubled ? 1 : 0;
    const int alpha = s.texture_alpha ? (c[3] + 1) * k[3] >> 8 : c[3];
    switch (s.function) {
    case 0:  // modulate
        for (int i = 0; i < 3; i++)
            c[i] = (c[i] + 1) * k[i] * (1 + twice) >> 8;
        c[3] = alpha;
        break;
    case 1:  // decal
        for (int i = 0; i < 3; i++)
            c[i] = s.texture_alpha ? ((c[i] + 1) * (255 - k[3]) + (k[i] + 1) * k[3]) >> (8 - twice) : k[i] << twice;
        break;
    case 2:  // blend with the environment colour
        for (int i = 0; i < 3; i++)
            c[i] = ((255 - k[i]) * c[i] + k[i] * static_cast<int>(s.env >> (8 * i) & 0xFF) + 255) >> (8 - twice);
        c[3] = alpha;
        break;
    case 3:  // replace
        for (int i = 0; i < 3; i++)
            c[i] = k[i] << twice;
        if (s.texture_alpha)
            c[3] = k[3];
        break;
    default:  // add
        for (int i = 0; i < 3; i++)
            c[i] = (c[i] + k[i]) << twice;
        c[3] = alpha;
        break;
    }
}

// `part` of 255 of the colour, the rest of the fog.
inline void put_fog(const ge::State& s, int part, int* c) {
    for (int i = 0; i < 3; i++)
        c[i] = (c[i] * part + static_cast<int>(s.fog_color >> (8 * i) & 0xFF) * (255 - part) + 255) >> 8;
}

// Twice an alpha is not held to 255, so that 255 less that may be below 0.
inline int factor(unsigned code, int other, const int* src, const int* dst, int fix) {
    switch (code) {
    case 0: return other;
    case 1: return 255 - other;
    case 2: return src[3];
    case 3: return 255 - src[3];
    case 4: return dst[3];
    case 5: return 255 - dst[3];
    case 6: return 2 * src[3];
    case 7: return 255 - 2 * src[3];
    case 8: return 2 * dst[3];
    case 9: return 255 - 2 * dst[3];
    default: return fix;
    }
}

inline int part(int color, int f) { return f < 0 ? -ge_exact::times(color, -f) : ge_exact::times(color, f); }

// Blends `c` with what is there, `d`; it may be below 0 or above 255 after it.
inline void blend(const ge::State& s, const int* d, int* c) {
    int out[3];
    for (int i = 0; i < 3; i++) {
        const int a = part(c[i], factor(s.source_factor, d[i], c, d, static_cast<int>(s.fix_a >> (8 * i) & 0xFF)));
        const int b = part(d[i], factor(s.dest_factor, c[i], c, d, static_cast<int>(s.fix_b >> (8 * i) & 0xFF)));
        switch (s.equation) {
        case 0: out[i] = a + b; break;
        case 1: out[i] = a - b; break;
        case 2: out[i] = b - a; break;
        case 3: out[i] = std::min(c[i], d[i]); break;
        case 4: out[i] = std::max(c[i], d[i]); break;
        default: out[i] = std::abs(c[i] - d[i]); break;
        }
    }
    std::copy_n(out, 3, c);
}

}  // namespace vitaemu::ge_draw
