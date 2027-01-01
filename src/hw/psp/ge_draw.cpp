// Pixels. Primitives wait in a batch with one frame and depth buffer; the batch is drawn in tiles
// by the workers, each tile in the order the primitives came, so that the picture is the same
// with any number of them.
#include <algorithm>
#include <cmath>
#include <cstring>

#include "hw/gpu/workers.h"
#include "hw/psp/ge_exact.h"
#include "hw/psp/ge_pixel.h"
#include "hw/register_list.h"

namespace vitaemu {

namespace cmd = ge::cmd;
using ge::Image;
using ge::kVideoRam;
using ge::kVideoRamSize;
using ge::Primitive;
using ge::Screen;
using ge::State;
using ge_draw::both;
using ge_draw::bytes_of;
using ge_draw::compare;
using ge_draw::dither_at;
using ge_draw::empty;
using ge_draw::exact_draw;
using ge_draw::exact_reach;
using ge_draw::logic;
using ge_draw::mix;
using ge_draw::pack_pixel;
using ge_draw::read_raw;
using ge_draw::Rect;
using ge_draw::tell;
using ge_draw::texel;
using ge_draw::widen_pixel;
using ge_draw::write_raw;

namespace {

constexpr int kTileWide = 64, kTileHigh = 32;
constexpr std::size_t kMostWaiting = 1 << 16;
// Less than this many pixels is not worth waking the workers for.
constexpr std::uint64_t kWorthSharing = 8192;

// The pixels a primitive can touch: those whose centres its corners enclose.
Rect reach(const Primitive& p) {
    const Screen* v = p.v;
    switch (p.kind) {
    case Primitive::Kind::point: return {v[0].x >> 4, v[0].y >> 4, (v[0].x >> 4) + 1, (v[0].y >> 4) + 1};
    case Primitive::Kind::line:
        return {std::min(v[0].x, v[1].x) >> 4, std::min(v[0].y, v[1].y) >> 4, (std::max(v[0].x, v[1].x) >> 4) + 1,
                (std::max(v[0].y, v[1].y) >> 4) + 1};
    case Primitive::Kind::sprite:
        return {(std::min(v[0].x, v[1].x) + 7) >> 4, (std::min(v[0].y, v[1].y) + 7) >> 4,
                ((std::max(v[0].x, v[1].x) - 9) >> 4) + 1, ((std::max(v[0].y, v[1].y) - 9) >> 4) + 1};
    default:
        return {(std::min({v[0].x, v[1].x, v[2].x}) + 7) >> 4, (std::min({v[0].y, v[1].y, v[2].y}) + 7) >> 4,
                ((std::max({v[0].x, v[1].x, v[2].x}) - 8) >> 4) + 1,
                ((std::max({v[0].y, v[1].y, v[2].y}) - 8) >> 4) + 1};
    }
}

Rect reach(const State& s, const Primitive& p) {
    return both(s.exact ? exact_reach(p) : reach(p), {s.left, s.top, s.right + 1, s.bottom + 1});
}

// ---- textures

std::uint32_t from_level(const State& s, unsigned level, float u, float v, bool linear) {
    const Image& image = *s.levels[level];
    u *= static_cast<float>(image.full_width) / static_cast<float>(s.levels[0]->full_width);
    v *= static_cast<float>(image.full_height) / static_cast<float>(s.levels[0]->full_height);
    if (!(u > -1e6f && u < 1e6f))
        u = 0;
    if (!(v > -1e6f && v < 1e6f))
        v = 0;
    if (!linear) {
        const int x = static_cast<int>(std::floor(u));
        const int y = static_cast<int>(std::floor(v));
        if (s.clock)
            tell(s, level, x, y, false);
        return texel(image, x, y, s.clamp_u, s.clamp_v);
    }
    // Between the four texels round the point, in sixteenths.
    const int fu = static_cast<int>(std::floor((u - 0.5f) * 16));
    const int fv = static_cast<int>(std::floor((v - 0.5f) * 16));
    const int x = fu >> 4;
    const int y = fv >> 4;
    if (s.clock)
        tell(s, level, x, y, true);
    const std::uint32_t top =
        mix(texel(image, x, y, s.clamp_u, s.clamp_v), texel(image, x + 1, y, s.clamp_u, s.clamp_v), fu & 15);
    const std::uint32_t under =
        mix(texel(image, x, y + 1, s.clamp_u, s.clamp_v), texel(image, x + 1, y + 1, s.clamp_u, s.clamp_v), fu & 15);
    return mix(top, under, fv & 15);
}

// `lod`: how much the texture is shrunk, in sixteenths of a level.
std::uint32_t sample(const State& s, float u, float v, int lod) {
    const int last = static_cast<int>(s.levels.size()) - 1;
    if (lod <= 0)
        return from_level(s, 0, u, v, s.mag_filter != 0);
    const bool linear = s.min_filter & 1;
    if (s.min_filter < 4)
        return from_level(s, 0, u, v, linear);
    if (s.min_filter < 6)  // the nearest level
        return from_level(s, static_cast<unsigned>(std::min((lod + 8) >> 4, last)), u, v, linear);
    const int low = std::min(lod >> 4, last);
    const std::uint32_t a = from_level(s, static_cast<unsigned>(low), u, v, linear);
    if (low == last)
        return a;
    return mix(a, from_level(s, static_cast<unsigned>(low) + 1, u, v, linear), static_cast<unsigned>(lod & 15));
}

int level_of(const State& s, float rho, float w) {
    float lod = 0;
    if (s.level_mode == 0) {
        lod = std::log2(std::max(rho, 1.0f / 1024));
    } else if (s.level_mode == 2) {
        lod = 1 + std::log2(std::max(std::fabs(s.slope * w), 1.0f / 1024));
    }
    return static_cast<int>(std::floor(lod * 16)) + s.bias;
}

bool wants_level(const State& s) { return s.textured && (s.levels.size() > 1 || (s.min_filter & 1) != s.mag_filter); }

// ---- one pixel

struct Fragment {
    float z = 0, fog = 1;
    float color[4] = {}, second[3] = {};
    float u = 0, v = 0;
    int lod = 0;
};

// What one step up or down of the stencil is in the frame buffer's alpha.
unsigned stencil_step(unsigned format) {
    switch (format) {
    case 3: return 1;
    case 2: return 17;
    case 1: return 255;
    default: return 0;
    }
}

// The stencil is what the frame buffer has as alpha.
unsigned stencil_op(unsigned op, unsigned old, const State& s) {
    const unsigned step = stencil_step(s.format);
    switch (op) {
    case 0: return old;
    case 1: return 0;
    case 2: return s.stencil_ref;
    case 3: return ~old & 255;
    case 4: return std::min(old + step, 255u);
    default: return old > step ? old - step : 0;
    }
}

int factor(unsigned code, bool source, int i, const int* src, const int* dst, std::uint32_t fix) {
    switch (code) {
    case 0: return source ? dst[i] : src[i];
    case 1: return 255 - (source ? dst[i] : src[i]);
    case 2: return src[3];
    case 3: return 255 - src[3];
    case 4: return dst[3];
    case 5: return 255 - dst[3];
    case 6: return std::min(2 * src[3], 255);
    case 7: return 255 - std::min(2 * src[3], 255);
    case 8: return std::min(2 * dst[3], 255);
    case 9: return 255 - std::min(2 * dst[3], 255);
    default: return static_cast<int>(fix >> (8 * i) & 0xFF);
    }
}

int byte_of(float v) {
    // NOLINTNEXTLINE(bugprone-incorrect-roundings): std::lround differs just below a half
    return std::clamp(static_cast<int>(v + 0.5f), 0, 255);
}

void pixel(const State& s, std::uint8_t* video, int x, int y, const Fragment& f) {
    const unsigned z = static_cast<unsigned>(std::clamp(f.z, 0.0f, 65535.0f));
    if (!s.clear && !s.through && (z < s.minz || z > s.maxz))
        return;
    int c[4];
    for (int i = 0; i < 4; i++)
        c[i] = byte_of(f.color[i]);

    if (s.textured) {
        const std::uint32_t t = sample(s, f.u, f.v, f.lod);
        const int k[4] = {int(t & 0xFF), int(t >> 8 & 0xFF), int(t >> 16 & 0xFF), int(t >> 24)};
        const auto times = [](int a, int b) { return a * (b + 1) >> 8; };
        const int alpha = s.texture_alpha ? k[3] : 255;
        switch (s.function) {
        case 0:  // modulate
            for (int i = 0; i < 3; i++)
                c[i] = times(c[i], k[i]);
            c[3] = times(c[3], alpha);
            break;
        case 1:  // decal
            for (int i = 0; i < 3; i++)
                c[i] = s.texture_alpha ? (c[i] * (255 - k[3]) + k[i] * k[3]) / 255 : k[i];
            break;
        case 2:  // blend with the environment colour
            for (int i = 0; i < 3; i++)
                c[i] = (c[i] * (255 - k[i]) + static_cast<int>(s.env >> (8 * i) & 0xFF) * k[i]) / 255;
            c[3] = times(c[3], alpha);
            break;
        case 3:  // replace
            for (int i = 0; i < 3; i++)
                c[i] = k[i];
            if (s.texture_alpha)
                c[3] = k[3];
            break;
        default:  // add
            for (int i = 0; i < 3; i++)
                c[i] = std::min(c[i] + k[i], 255);
            c[3] = times(c[3], alpha);
            break;
        }
        if (s.doubled) {
            for (int i = 0; i < 3; i++)
                c[i] = std::min(2 * c[i], 255);
        }
    }
    if (s.specular) {
        for (int i = 0; i < 3; i++)
            c[i] = std::min(c[i] + byte_of(f.second[i]), 255);
    }
    if (s.fogged) {
        const int part = byte_of(f.fog * 255);
        for (int i = 0; i < 3; i++)
            c[i] = (c[i] * part + static_cast<int>(s.fog_color >> (8 * i) & 0xFF) * (255 - part)) / 255;
    }
    const auto packed = [&] {
        return static_cast<std::uint32_t>(c[0]) | static_cast<std::uint32_t>(c[1]) << 8 |
               static_cast<std::uint32_t>(c[2]) << 16;
    };
    if (s.color_test && !compare(s.color_func, packed() & s.color_mask, s.color_ref & s.color_mask))
        return;
    if (s.alpha_test && !compare(s.alpha_func, c[3] & s.alpha_mask, s.alpha_ref & s.alpha_mask))
        return;

    std::uint8_t* const at = video + s.fb + (static_cast<std::size_t>(y) * s.fb_width + x) * bytes_of(s.format);
    const std::uint32_t old = widen_pixel(read_raw(at, s.format), s.format);
    std::uint8_t* const depth = video + s.zb + (static_cast<std::size_t>(y) * s.zb_width + x) * 2;
    unsigned stencil = old >> 24;
    const auto store = [&](std::uint32_t color) {
        write_raw(at, s.format, pack_pixel((color & ~s.keep) | (old & s.keep), s.format));
    };
    // A test that fails may still change the stencil.
    const auto reject = [&](unsigned op) {
        if (op)
            store((old & 0xFFFFFF) | stencil_op(op, stencil, s) << 24);
    };
    if (s.stencil_test && !compare(s.stencil_func, s.stencil_ref & s.stencil_mask, stencil & s.stencil_mask)) {
        reject(s.sfail);
        return;
    }
    if (s.depth_test && !compare(s.depth_func, z, static_cast<unsigned>(depth[0] | depth[1] << 8))) {
        if (s.stencil_test)
            reject(s.zfail);
        return;
    }
    if (s.depth_write) {
        depth[0] = static_cast<std::uint8_t>(z);
        depth[1] = static_cast<std::uint8_t>(z >> 8);
    }
    if (s.clear) {
        std::uint32_t color = old;
        if (s.clear_color)
            color = (color & 0xFF000000) | packed();
        if (s.clear_alpha)
            color = (color & 0xFFFFFF) | static_cast<std::uint32_t>(c[3]) << 24;
        store(color);
        return;
    }
    if (s.stencil_test)
        stencil = stencil_op(s.zpass, stencil, s);

    if (s.blended) {
        const int d[4] = {int(old & 0xFF), int(old >> 8 & 0xFF), int(old >> 16 & 0xFF), int(old >> 24)};
        int out[3];
        for (int i = 0; i < 3; i++) {
            const int a = c[i] * factor(s.source_factor, true, i, c, d, s.fix_a);
            const int b = d[i] * factor(s.dest_factor, false, i, c, d, s.fix_b);
            switch (s.equation) {
            case 0: out[i] = (a + b) / 255; break;
            case 1: out[i] = (a - b) / 255; break;
            case 2: out[i] = (b - a) / 255; break;
            case 3: out[i] = std::min(c[i], d[i]); break;
            case 4: out[i] = std::max(c[i], d[i]); break;
            default: out[i] = std::abs(c[i] - d[i]); break;
            }
        }
        for (int i = 0; i < 3; i++)
            c[i] = std::clamp(out[i], 0, 255);
    }
    if (s.dithered) {
        const std::int8_t offset = dither_at(s, x, y);
        for (int i = 0; i < 3; i++)
            c[i] = std::clamp(c[i] + offset, 0, 255);
    }
    std::uint32_t color = packed();
    if (s.logic)
        color = logic(s.logic_op, color, old & 0xFFFFFF) & 0xFFFFFF;
    store(color | stencil << 24);
}

// ---- primitives; each returns how many pixels of `area` it covered

std::uint64_t draw_triangle(const State& s, std::uint8_t* video, const Primitive& p, const Rect& area) {
    const Screen* v = p.v;
    // For each corner the side across from it: its value at a point says how near that corner
    // the point is. A point on a side belongs to the triangle below or to the right of it.
    std::int64_t dx[3];
    std::int64_t dy[3];
    std::int64_t row[3];
    std::int64_t bias[3];
    const std::int64_t cx = std::int64_t{area.left} * 16 + 8;
    const std::int64_t cy = std::int64_t{area.top} * 16 + 8;
    for (int i = 0; i < 3; i++) {
        const Screen& a = v[(i + 1) % 3];
        const Screen& b = v[(i + 2) % 3];
        dx[i] = b.x - a.x;
        dy[i] = b.y - a.y;
        bias[i] = dy[i] < 0 || (dy[i] == 0 && dx[i] > 0) ? 0 : -1;
        row[i] = dx[i] * (cy - a.y) - dy[i] * (cx - a.x);
    }
    const std::int64_t whole = dx[2] * (v[2].y - v[0].y) - dy[2] * (v[2].x - v[0].x);
    const float scale = 1.0f / static_cast<float>(whole);

    // How the texture coordinates change from one pixel to the next, before the division.
    const bool levels = wants_level(s);
    float s_x = 0;
    float s_y = 0;
    float t_x = 0;
    float t_y = 0;
    float q_x = 0;
    float q_y = 0;
    if (levels) {
        for (int i = 0; i < 3; i++) {
            const float lx = static_cast<float>(-dy[i] * 16) * scale;
            const float ly = static_cast<float>(dx[i] * 16) * scale;
            s_x += lx * v[i].u * v[i].iw;
            s_y += ly * v[i].u * v[i].iw;
            t_x += lx * v[i].v * v[i].iw;
            t_y += ly * v[i].v * v[i].iw;
            q_x += lx * v[i].q * v[i].iw;
            q_y += ly * v[i].q * v[i].iw;
        }
    }

    std::uint64_t covered = 0;
    Fragment f;
    for (int y = area.top; y < area.bottom; y++) {
        std::int64_t e[3] = {row[0], row[1], row[2]};
        for (int x = area.left; x < area.right; x++) {
            if (e[0] + bias[0] >= 0 && e[1] + bias[1] >= 0 && e[2] + bias[2] >= 0) {
                covered++;
                const float l0 = static_cast<float>(e[0]) * scale;
                const float l1 = static_cast<float>(e[1]) * scale;
                const float l2 = 1 - l0 - l1;
                // Only the texture is in perspective; the rest goes straight across the screen.
                const auto across = [&](float a, float b, float c) { return a * l0 + b * l1 + c * l2; };
                f.z = across(v[0].z, v[1].z, v[2].z);
                f.color[0] = across(v[0].r, v[1].r, v[2].r);
                f.color[1] = across(v[0].g, v[1].g, v[2].g);
                f.color[2] = across(v[0].b, v[1].b, v[2].b);
                f.color[3] = across(v[0].a, v[1].a, v[2].a);
                if (s.specular) {
                    f.second[0] = across(v[0].sr, v[1].sr, v[2].sr);
                    f.second[1] = across(v[0].sg, v[1].sg, v[2].sg);
                    f.second[2] = across(v[0].sb, v[1].sb, v[2].sb);
                }
                if (s.fogged)
                    f.fog = across(v[0].fog, v[1].fog, v[2].fog);
                if (s.textured) {
                    const float w0 = l0 * v[0].iw;
                    const float w1 = l1 * v[1].iw;
                    const float w2 = l2 * v[2].iw;
                    const float sq = w0 * v[0].q + w1 * v[1].q + w2 * v[2].q;
                    const float one = sq != 0 ? 1 / sq : 0;
                    f.u = (w0 * v[0].u + w1 * v[1].u + w2 * v[2].u) * one;
                    f.v = (w0 * v[0].v + w1 * v[1].v + w2 * v[2].v) * one;
                    if (levels) {
                        const float rho = std::max({std::fabs(s_x - f.u * q_x), std::fabs(t_x - f.v * q_x),
                                                    std::fabs(s_y - f.u * q_y), std::fabs(t_y - f.v * q_y)}) *
                                          std::fabs(one);
                        f.lod = level_of(s, rho, 1 / (w0 + w1 + w2));
                    }
                }
                pixel(s, video, x, y, f);
            }
            for (int i = 0; i < 3; i++)
                e[i] -= dy[i] * 16;
        }
        for (int i = 0; i < 3; i++)
            row[i] += dx[i] * 16;
    }
    return covered;
}

void flat(Fragment& f, const Screen& v) {
    f.z = v.z;
    f.fog = v.fog;
    f.color[0] = v.r;
    f.color[1] = v.g;
    f.color[2] = v.b;
    f.color[3] = v.a;
    f.second[0] = v.sr;
    f.second[1] = v.sg;
    f.second[2] = v.sb;
}

std::uint64_t draw_sprite(const State& s, std::uint8_t* video, const Primitive& p, const Rect& area) {
    const Screen& a = p.v[0];
    const Screen& b = p.v[1];
    Fragment f;
    flat(f, b);  // colour, depth and fog are the second corner's
    const auto wide = static_cast<float>(b.x - a.x);
    const auto high = static_cast<float>(b.y - a.y);
    // Corners the other way than top left and bottom right turn the texture by a quarter.
    const bool turned = (a.x < b.x) != (a.y < b.y);
    if (wants_level(s)) {
        const float rho = std::max(std::fabs((b.u - a.u) * 16 / (turned ? high : wide)),
                                   std::fabs((b.v - a.v) * 16 / (turned ? wide : high)));
        f.lod = level_of(s, rho, 1 / b.iw);
    }
    for (int y = area.top; y < area.bottom; y++) {
        const float down = static_cast<float>(y * 16 + 8 - a.y) / high;
        for (int x = area.left; x < area.right; x++) {
            const float along = static_cast<float>(x * 16 + 8 - a.x) / wide;
            f.u = a.u + (b.u - a.u) * (turned ? down : along);
            f.v = a.v + (b.v - a.v) * (turned ? along : down);
            pixel(s, video, x, y, f);
        }
    }
    return std::uint64_t(area.right - area.left) * (area.bottom - area.top);
}

std::uint64_t draw_line(const State& s, std::uint8_t* video, const Primitive& p, const Rect& area) {
    const Screen& a = p.v[0];
    const Screen& b = p.v[1];
    const int dx = b.x - a.x;
    const int dy = b.y - a.y;
    const bool flat_one = std::abs(dx) >= std::abs(dy);
    const int major = flat_one ? dx : dy;
    const int start = flat_one ? a.x : a.y;
    if (!major)
        return 0;
    // One pixel for each centre the longer direction passes, the far end left out.
    const int first = (std::min(start, start + major) + 7) >> 4;
    const int last = (std::max(start, start + major) - 9) >> 4;
    std::uint64_t covered = 0;
    Fragment f;
    for (int n = first; n <= last; n++) {
        const float t = static_cast<float>(n * 16 + 8 - start) / static_cast<float>(major);
        const int other = static_cast<int>(
            std::floor((static_cast<float>(flat_one ? a.y : a.x) + t * static_cast<float>(flat_one ? dy : dx)) / 16));
        const int x = flat_one ? n : other;
        const int y = flat_one ? other : n;
        if (x < area.left || x >= area.right || y < area.top || y >= area.bottom)
            continue;
        const auto at = [&](float from, float to) { return from + (to - from) * t; };
        f.z = at(a.z, b.z);
        f.fog = at(a.fog, b.fog);
        f.color[0] = at(a.r, b.r);
        f.color[1] = at(a.g, b.g);
        f.color[2] = at(a.b, b.b);
        f.color[3] = at(a.a, b.a);
        f.second[0] = at(a.sr, b.sr);
        f.second[1] = at(a.sg, b.sg);
        f.second[2] = at(a.sb, b.sb);
        const float q = at(a.q, b.q);
        f.u = at(a.u, b.u) / q;
        f.v = at(a.v, b.v) / q;
        covered++;
        pixel(s, video, x, y, f);
    }
    return covered;
}

std::uint64_t draw(const State& s, std::uint8_t* video, const Primitive& p, const Rect& area) {
    if (s.exact)
        return exact_draw(s, video, p, area);
    switch (p.kind) {
    case Primitive::Kind::triangle: return draw_triangle(s, video, p, area);
    case Primitive::Kind::sprite: return draw_sprite(s, video, p, area);
    case Primitive::Kind::line: return draw_line(s, video, p, area);
    default: {
        Fragment f;
        flat(f, p.v[0]);
        const float q = p.v[0].q != 0 ? p.v[0].q : 1;
        f.u = p.v[0].u / q;
        f.v = p.v[0].v / q;
        pixel(s, video, area.left, area.top, f);
        return 1;
    }
    }
}

}  // namespace

// The frame and depth buffers are always in video RAM: a pointer is an offset there, or its
// address.
std::uint32_t Ge::target_offset(unsigned pointer, unsigned width) const {
    const std::uint32_t high = arg(width) >> 16 & 0xFF;
    const std::uint32_t low = arg(pointer) & 0xFFFFF0;
    if ((high & 0xBF) != 0 && (high & 0xBF) != 0x04)
        throw GeUnknown("a picture outside the video RAM");
    if (exact_)
        return low % kVideoRamSize;
    if (low >= kVideoRamSize)
        throw GeUnknown("a picture in a mirror of the video RAM: its order is not known");
    return low;
}

// What the driver has the video RAM's control say about the order of depth buffers.
std::uint32_t Ge::depth_order() const {
    const std::uint32_t order = edram_->peek(0x70) & 1 ? 0 : edram_->peek(0x80) << 1;
    if (order && (order < 0x200 || order > 0x1000 || order & (order - 1)))
        throw GeUnknown("the video RAM's order " + std::to_string(order));
    return order;
}

std::uint32_t Ge::mirrored(std::uint32_t offset, bool wide) const {
    return ge_exact::depth_place(offset, depth_order(), wide);
}

std::pair<std::uint32_t, std::uint32_t> Ge::extent(const State& s, bool depth, std::uint64_t right,
                                                   std::uint64_t bottom) const {
    const std::uint64_t at = depth ? s.zb : s.fb;
    const std::uint64_t width = depth ? s.zb_width : s.fb_width;
    const std::uint64_t size = depth ? 2 : bytes_of(s.format);
    std::uint64_t from = at;
    std::uint64_t to = at + ((bottom - 1) * width + right) * size;
    if (s.exact) {
        const auto shifted = [](const State& one) { return one.shift_x != 0; };
        if (shifted(s) || std::ranges::any_of(states_, shifted))  // a row may start before itself
            from -= std::min(from, 4 * size);
        if (depth) {
            const std::uint64_t block = ge_exact::depth_block(s.depth_order);
            from = from / block * block;
            to = (to + block - 1) / block * block;
        }
    }
    return {static_cast<std::uint32_t>(from), static_cast<std::uint32_t>(std::min<std::uint64_t>(to, kVideoRamSize))};
}

std::uint32_t Ge::make_state(bool through) {
    if (batch_.size() > kMostWaiting)
        flush();
    if (state_fresh_ && !states_.empty() && states_.back().through == through)
        return static_cast<std::uint32_t>(states_.size() - 1);
    State s;
    s.through = through;
    s.clear = on(cmd::cmode);
    s.format = arg(cmd::fpf);
    if (s.format > 3)
        throw GeUnknown("frame format " + std::to_string(s.format));
    s.fb = target_offset(cmd::fbp, cmd::fbw);
    s.fb_width = arg(cmd::fbw) & 0x7FC;
    s.zb = target_offset(cmd::zbp, cmd::zbw);
    s.zb_width = arg(cmd::zbw) & 0x7FC;
    if (!s.fb_width)
        throw GeUnknown("a frame buffer with a row of no pixels");
    const auto x_of = [&](unsigned c) { return static_cast<int>(arg(c) & 0x3FF); };
    const auto y_of = [&](unsigned c) { return static_cast<int>(arg(c) >> 10 & 0x3FF); };
    s.left = std::max(x_of(cmd::scissor1), x_of(cmd::region1));
    s.top = std::max(y_of(cmd::scissor1), y_of(cmd::region1));
    s.right = std::min(x_of(cmd::scissor2), x_of(cmd::region2));
    s.bottom = std::min(y_of(cmd::scissor2), y_of(cmd::region2));
    if (exact_) {
        s.exact = true;
        s.shift_x = (x_of(cmd::region1) + 3) & ~3;
        s.shift_y = y_of(cmd::region1);
        s.reversed = x_of(cmd::region1) & 1;
        s.depth_order = depth_order();
        s.antialiased = on(cmd::aae);
    }
    s.minz = arg(cmd::minz) & 0xFFFF;
    s.maxz = arg(cmd::maxz) & 0xFFFF;
    s.keep = arg(cmd::pmsk1) | (arg(cmd::pmsk2) & 0xFF) << 24;
    if (on(cmd::aae) && !exact_)
        throw GeUnknown("drawing with antialiasing");

    if (s.clear) {
        const std::uint32_t a = arg(cmd::cmode);
        s.clear_color = a >> 8 & 1;
        s.clear_alpha = a >> 9 & 1;
        s.clear_depth = a >> 10 & 1;
        s.depth_write = s.clear_depth;
        s.dithered = exact_ && on(cmd::dte);
    } else {
        s.textured = on(cmd::tme);
        s.fogged = on(cmd::fge) && !through;
        s.dithered = on(cmd::dte);
        s.blended = on(cmd::abe);
        s.alpha_test = on(cmd::ate);
        s.depth_test = on(cmd::zte);
        s.stencil_test = on(cmd::ste);
        s.color_test = on(cmd::cte);
        s.logic = on(cmd::loe);
        s.depth_write = s.depth_test && !on(cmd::zmsk);
        s.specular = !through && on(cmd::lte) && on(cmd::lmode);
    }
    if ((s.depth_test || s.depth_write) && !s.zb_width)
        throw GeUnknown("a depth buffer with a row of no pixels");

    s.alpha_func = arg(cmd::atest) & 7;
    s.alpha_ref = arg(cmd::atest) >> 8 & 0xFF;
    s.alpha_mask = arg(cmd::atest) >> 16 & 0xFF;
    s.stencil_func = arg(cmd::stest) & 7;
    s.stencil_ref = arg(cmd::stest) >> 8 & 0xFF;
    s.stencil_mask = arg(cmd::stest) >> 16 & 0xFF;
    s.sfail = arg(cmd::sop) & 7;
    s.zfail = arg(cmd::sop) >> 8 & 7;
    s.zpass = arg(cmd::sop) >> 16 & 7;
    if (s.stencil_test && (s.sfail > 5 || s.zfail > 5 || s.zpass > 5))
        throw GeUnknown("a stencil operation above 5");
    s.depth_func = arg(cmd::ztest) & 7;
    s.color_func = arg(cmd::ctest) & 3;
    s.color_ref = arg(cmd::cref);
    s.color_mask = arg(cmd::cmsk);
    s.logic_op = arg(cmd::lop) & 15;
    s.source_factor = arg(cmd::blend) & 15;
    s.dest_factor = arg(cmd::blend) >> 4 & 15;
    s.equation = arg(cmd::blend) >> 8 & 7;
    if (exact_) {
        s.blended = s.blended && s.equation < 6;
    } else if (s.blended && (s.source_factor > 10 || s.dest_factor > 10 || s.equation > 5)) {
        throw GeUnknown("blending " + std::to_string(arg(cmd::blend)));
    }
    s.fix_a = arg(cmd::fixa);
    s.fix_b = arg(cmd::fixb);
    s.fog_color = arg(cmd::fc);
    for (unsigned n = 0; n < 16; n++) {
        const unsigned four = arg(cmd::dith1 + n / 4) >> (4 * (n % 4)) & 15;
        s.dither[n] = static_cast<std::int8_t>(four < 8 ? static_cast<int>(four) : static_cast<int>(four) - 16);
    }

    // One batch has one frame and one depth buffer.
    if (!states_.empty()) {
        const State& last = states_.back();
        if (last.fb != s.fb || last.fb_width != s.fb_width || last.format != s.format || last.zb != s.zb ||
            last.zb_width != s.zb_width)
            flush();
    }

    bool own_texture = false;
    if (s.textured) {
        s.function = arg(cmd::tfunc) & 7;
        if (s.function > 4 && !exact_)
            throw GeUnknown("texture function " + std::to_string(s.function));
        s.texture_alpha = arg(cmd::tfunc) >> 8 & 1;
        s.doubled = arg(cmd::tfunc) >> 16 & 1;
        s.clamp_u = arg(cmd::twrap) & 1;
        s.clamp_v = arg(cmd::twrap) >> 8 & 1;
        s.min_filter = arg(cmd::tfilter) & 7;
        s.mag_filter = arg(cmd::tfilter) >> 8 & 1;
        if ((s.min_filter == 2 || s.min_filter == 3) && !exact_)
            throw GeUnknown("texture filter " + std::to_string(s.min_filter));
        s.level_mode = arg(cmd::tlevel) & 3;
        if (s.level_mode == 3 && !exact_)
            throw GeUnknown("texture level mode 3");
        s.bias = static_cast<std::int32_t>(arg(cmd::tlevel) << 8) >> 24;  // bits 16 to 23, signed
        s.slope = value(cmd::tslope);
        s.env = arg(cmd::tec);
        s.clock = texture_clock_.get();
        const unsigned last = exact_ && s.min_filter < 4 ? 0 : arg(cmd::tmode) >> 16 & 7;
        const std::uint64_t lines = static_cast<std::uint64_t>(s.bottom) + 1;
        const auto meets = [&](const Kept& t, bool depth) {
            const auto [from, to] = extent(s, depth, depth ? s.zb_width : s.fb_width, lines);
            return from < t.to && t.from < to;
        };
        for (unsigned level = 0; level <= last; level++) {
            const Kept kept = texture_level(level);
            own_texture = own_texture || meets(kept, false) || (s.depth_write && meets(kept, true));
            s.levels.push_back(kept.image);
            if (texture_clock_)
                s.memory.push_back(GeTextureClock::level(arg(cmd::tpf) & 0xF, arg(cmd::tmode) & 1, kept.to != 0));
        }
    }
    states_.push_back(std::move(s));
    // Drawing from the picture that is being drawn: the next primitive looks again.
    state_fresh_ = !own_texture;
    return static_cast<std::uint32_t>(states_.size() - 1);
}

void Ge::add(const Primitive& p) {
    const State& s = states_[p.state];
    const Rect r = reach(s, p);
    if (empty(r))
        return;
    const auto inside = [&](std::uint32_t at, unsigned width, unsigned size) {
        std::int64_t left = r.left - s.shift_x;
        std::int64_t right = r.right - s.shift_x;
        if (s.reversed) {
            left &= ~std::int64_t{3};
            right = ((right - 1) | 3) + 1;
        }
        const std::int64_t top = r.top - s.shift_y;
        const std::int64_t last = r.bottom - 1 - s.shift_y;
        return at + (top * width + left) * size >= 0 &&
               at + (last * width + right) * size <= std::int64_t{kVideoRamSize};
    };
    if (!inside(s.fb, s.fb_width, bytes_of(s.format)) ||
        ((s.depth_test || s.depth_write) && !inside(s.zb, s.zb_width, 2)))
        throw GeUnknown("drawing past the end of the video RAM");
    dirty_right_ = std::max(dirty_right_, static_cast<std::uint32_t>(r.right));
    dirty_bottom_ = std::max(dirty_bottom_, static_cast<std::uint32_t>(r.bottom));
    batch_.push_back(p);
}

bool Ge::pending_overlaps(std::uint32_t from, std::uint32_t to) const {
    if (batch_.empty())
        return false;
    const auto meets = [&](const State& s, bool depth) {
        const auto [start, end] = extent(s, depth, dirty_right_, dirty_bottom_);
        return start < to && from < end;
    };
    if (meets(states_.front(), false))
        return true;
    for (const State& one : states_) {
        if (one.depth_test || one.depth_write)
            return meets(one, true);
    }
    return false;
}

void Ge::flush() {
    state_fresh_ = false;
    if (batch_.empty()) {
        states_.clear();
        return;
    }
    std::uint8_t* const video = memory(kVideoRam, kVideoRamSize);
    if (!video)
        throw GeUnknown("there is no video RAM");

    const State& first = states_[batch_.front().state];
    const auto [fb, fb_end] = extent(first, false, dirty_right_, dirty_bottom_);
    std::uint32_t zb = 0;
    std::uint32_t zb_end = 0;
    bool shifted = false;
    for (const State& s : states_) {
        if (s.depth_test || s.depth_write)
            std::tie(zb, zb_end) = extent(s, true, dirty_right_, dirty_bottom_);
        shifted = shifted || s.shift_x || s.shift_y;
    }
    // Where two pixels of the picture are the same memory, tiles cannot go side by side. Nor can they where the
    // order of what is read from the textures counts.
    const bool shared = texture_clock_ || shifted || (zb_end && zb < fb_end && fb < zb_end) ||
                        dirty_right_ > first.fb_width || (zb_end && dirty_right_ > first.zb_width);

    std::uint64_t covered = 0;
    if (shared) {
        for (const Primitive& p : batch_) {
            const State& s = states_[p.state];
            covered += draw(s, video, p, reach(s, p));
        }
    } else {
        const unsigned across = (dirty_right_ + kTileWide - 1) / kTileWide;
        const unsigned down = (dirty_bottom_ + kTileHigh - 1) / kTileHigh;
        std::vector<std::vector<std::uint32_t>> bins(std::size_t{across} * down);
        std::uint64_t work = 0;
        for (std::uint32_t n = 0; n < batch_.size(); n++) {
            const Rect r = reach(states_[batch_[n].state], batch_[n]);
            work += std::uint64_t(r.right - r.left) * (r.bottom - r.top);
            for (int y = r.top / kTileHigh; y <= (r.bottom - 1) / kTileHigh; y++) {
                for (int x = r.left / kTileWide; x <= (r.right - 1) / kTileWide; x++)
                    bins[static_cast<std::size_t>(y) * across + x].push_back(n);
            }
        }
        std::vector<std::uint64_t> counts(bins.size());
        const auto tile = [&](std::size_t t) {
            const int x = static_cast<int>(t % across) * kTileWide;
            const int y = static_cast<int>(t / across) * kTileHigh;
            const Rect there{x, y, x + kTileWide, y + kTileHigh};
            for (const std::uint32_t n : bins[t]) {
                const Primitive& p = batch_[n];
                const State& s = states_[p.state];
                const Rect r = both(reach(s, p), there);
                // A point or a line has its pixel or not; the others are cut to the tile.
                if (!empty(r))
                    counts[t] += draw(s, video, p, r);
            }
        };
        if (work < kWorthSharing) {
            for (std::size_t t = 0; t < bins.size(); t++)
                tile(t);
        } else {
            if (!workers_)
                workers_ = std::make_unique<Workers>(worker_count_);
            workers_->run(bins.size(), [&](unsigned, std::size_t t) { tile(t); });
        }
        for (const std::uint64_t n : counts)
            covered += n;
    }
    pixels_ += covered;

    batch_.clear();
    states_.clear();
    dirty_right_ = dirty_bottom_ = 0;
    // What was drawn is no longer what was decoded from there.
    forget_textures(fb, fb_end);
    if (zb_end)
        forget_textures(zb, zb_end);
}

}  // namespace vitaemu
