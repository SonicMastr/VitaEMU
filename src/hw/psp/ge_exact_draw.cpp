// Pixels as a PSP has them, bit for bit where that is known (--psp-exact). The rules are those that
// PPSSPP's authors measured on a PSP: https://www.ppsspp.org/docs/psp-hardware/gpu/ and the comments of
// GPU/Software in its source. What no measurement says is listed in docs/hardware/psp.md, "Exactly".
//
// In a Primitive of this way z, the colours and the fog are whole numbers from 0, and u, v and q are
// what goes straight across the screen: already times the reciprocal of w.
#include <array>
#include <cmath>
#include <cstdlib>
#include <limits>

#include "hw/psp/ge_exact.h"
#include "hw/psp/ge_pixel.h"

namespace vitaemu::ge_draw {

using ge::Image;
using ge::Primitive;
using ge::Screen;
using ge::State;
using ge_exact::cut;
using ge_exact::depth_place;
using ge_exact::exponent;
using ge_exact::log16;
using ge_exact::reciprocal;
using ge_exact::Setup;
using ge_exact::texture_coordinate;

namespace {

struct Fragment {
    int z = 0, fog = 255;
    int color[4] = {}, second[3] = {};
    float u = 0, v = 0;  // a whole texture is 1
    int detail = 0;      // how much the texture is shrunk, in sixteenths of a level
};

// ---- textures

int sixteenths(float u, unsigned size) {
    const float p = u * static_cast<float>(size) * 16;
    return p > -2147483648.0f && p < 2147483648.0f ? static_cast<int>(p) : std::numeric_limits<int>::min();
}

std::uint32_t from_level(const State& s, unsigned level, float u, float v, bool linear) {
    const Image& image = *s.levels[level];
    int x = sixteenths(u, image.full_width);
    int y = sixteenths(v, image.full_height);
    if (!linear) {
        x >>= 4;
        y >>= 4;
        if (s.clock)
            tell(s, level, x, y, false);
        return texel(image, x, y, s.clamp_u, s.clamp_v);
    }
    x = static_cast<int>(static_cast<unsigned>(x) - 8);
    y = static_cast<int>(static_cast<unsigned>(y) - 8);
    const unsigned fu = x & 15;
    const unsigned fv = y & 15;
    x >>= 4;
    y >>= 4;
    if (s.clock)
        tell(s, level, x, y, true);
    const std::uint32_t top =
        mix(texel(image, x, y, s.clamp_u, s.clamp_v), texel(image, x + 1, y, s.clamp_u, s.clamp_v), fu);
    const std::uint32_t under =
        mix(texel(image, x, y + 1, s.clamp_u, s.clamp_v), texel(image, x + 1, y + 1, s.clamp_u, s.clamp_v), fu);
    return mix(top, under, fv);
}

std::uint32_t sample(const State& s, const Fragment& f) {
    const bool between = s.min_filter & 2;  // two levels
    const int last = static_cast<int>(s.levels.size()) - 1;
    unsigned level = 0;
    unsigned part = 0;
    if (f.detail > 0 && last > 0) {
        const int at = std::min(f.detail, last * 16);
        level = static_cast<unsigned>(between ? at : at + 8) >> 4;
        part = between ? at & 15 : 0;
    }
    const bool linear = f.detail > 0 ? s.min_filter & 1 : s.mag_filter != 0;
    const std::uint32_t a = from_level(s, level, f.u, f.v, linear);
    return part ? mix(a, from_level(s, level + 1, f.u, f.v, linear), part) : a;
}

bool wants_detail(const State& s) { return s.textured && (s.levels.size() > 1 || (s.min_filter & 1) != s.mag_filter); }

// `gradient`: the most that the texture moves from a pixel to the next, in texels, before the division by q.
int detail_of(const State& s, float gradient, float q) {
    int d = s.bias;
    if (s.level_mode == 0) {
        d += log16(gradient) - log16(q);
    } else if (s.level_mode == 2) {
        d += 16 + log16(s.slope) - log16(q);
    }
    return d;
}

// ---- one pixel

// The stencil is what the frame buffer has as alpha.
unsigned stencil_op(unsigned op, unsigned old, const State& s) {
    switch (op) {
    case 1: return 0;
    case 2: return s.stencil_ref;
    case 3: return ~old & 255;
    case 4:
        if (s.format == 3)
            return std::min(old + 1, 255u);
        if (s.format == 1)
            return 255;
        return old < 0xF0 ? old + 0x10 : old;
    case 5:
        if (s.format == 3)
            return old ? old - 1 : 0;
        if (s.format == 1)
            return 0;
        return old >= 0x10 ? old - 0x10 : old;
    default: return old;
    }
}

void pixel(const State& s, std::uint8_t* video, int x, int y, const Fragment& f) {
    if (!s.through && (f.z < static_cast<int>(s.minz) || f.z > static_cast<int>(s.maxz)))
        return;
    int c[4] = {f.color[0], f.color[1], f.color[2], f.color[3]};
    if (s.textured)
        put_texel(s, sample(s, f), c);
    if (s.specular) {
        for (int i = 0; i < 3; i++)
            c[i] += f.second[i] << (s.textured && s.doubled ? 1 : 0);
    }
    for (int& i : c)
        i = std::clamp(i, 0, 255);
    const auto packed = [&] {
        return static_cast<std::uint32_t>(c[0]) | static_cast<std::uint32_t>(c[1]) << 8 |
               static_cast<std::uint32_t>(c[2]) << 16;
    };
    if (s.alpha_test && !compare(s.alpha_func, c[3] & s.alpha_mask, s.alpha_ref & s.alpha_mask))
        return;
    if (s.fogged)
        put_fog(s, f.fog, c);
    if (s.color_test && !compare(s.color_func, packed() & s.color_mask, s.color_ref & s.color_mask))
        return;

    // Where it goes: region 1 is taken off, and a row that starts at an odd one has its fours the other way round.
    y -= s.shift_y;
    x = s.reversed ? (x - s.shift_x) ^ 3 : x - s.shift_x;
    std::uint8_t* const at = video + s.fb + (std::ptrdiff_t{y} * s.fb_width + x) * bytes_of(s.format);
    std::uint8_t* const depth =
        video + depth_place(static_cast<std::uint32_t>(std::ptrdiff_t{s.zb} + (std::ptrdiff_t{y} * s.zb_width + x) * 2),
                            s.depth_order, s.format == 3);
    const std::uint32_t raw = read_raw(at, s.format);
    const std::uint32_t old = widen_pixel(raw, s.format);
    // Alpha is written by a stencil test and by clearing it, by nothing else.
    const std::uint32_t kept = pack_pixel(s.keep | (s.stencil_test || s.clear_alpha ? 0 : 0xFF000000), s.format);
    const auto store = [&](std::uint32_t color) {
        write_raw(at, s.format, (pack_pixel(color, s.format) & ~kept) | (raw & kept));
    };
    unsigned stencil = s.clear ? static_cast<unsigned>(c[3]) : old >> 24;
    const auto reject = [&](unsigned op) { store((old & 0xFFFFFF) | stencil_op(op, stencil, s) << 24); };
    if (s.stencil_test && !compare(s.stencil_func, s.stencil_ref & s.stencil_mask, stencil & s.stencil_mask)) {
        reject(s.sfail);
        return;
    }
    if (s.depth_test &&
        !compare(s.depth_func, static_cast<unsigned>(f.z), static_cast<unsigned>(depth[0] | depth[1] << 8))) {
        if (s.stencil_test)
            reject(s.zfail);
        return;
    }
    if (s.stencil_test)
        stencil = stencil_op(s.zpass, stencil, s);
    if (s.depth_write) {
        depth[0] = static_cast<std::uint8_t>(f.z);
        depth[1] = static_cast<std::uint8_t>(f.z >> 8);
    }

    if (s.blended) {
        const int d[4] = {int(old & 0xFF), int(old >> 8 & 0xFF), int(old >> 16 & 0xFF), int(old >> 24)};
        blend(s, d, c);
    }
    const std::int8_t offset = s.dithered ? dither_at(s, x, y) : std::int8_t{0};
    for (int i = 0; i < 3; i++)
        c[i] = std::clamp(c[i] + offset, 0, 255);
    std::uint32_t color = packed();
    if (s.logic)
        color = logic(s.logic_op, color, old) & 0xFFFFFF;
    if (s.clear && !s.clear_color)
        color = old & 0xFFFFFF;
    store(color | stencil << 24);
}

// ---- what goes straight across the screen

// In 1/2^14 for each sixteenth of a pixel. A narrow triangle's slopes may be so steep that a part of the sum is
// past 64 bits; what is asked for never is, so that it does not matter how often it goes round.
struct Plane {
    std::uint64_t base = 0, x = 0, y = 0;
    int at(int px, int py) const {
        return static_cast<int>(static_cast<std::int64_t>(base +
                                                          x * static_cast<std::uint64_t>(std::int64_t{px} * 16 + 8) +
                                                          y * static_cast<std::uint64_t>(std::int64_t{py} * 16 + 8)) >>
                                14);
    }
    double most() const {  // the steeper slope, to one side or the other, for a pixel
        return std::max(std::fabs(static_cast<double>(static_cast<std::int64_t>(x))),
                        std::fabs(static_cast<double>(static_cast<std::int64_t>(y)))) *
               16 / 16384;
    }
};

struct Point {
    std::int64_t x, y;
};

class Slopes {
public:
    Slopes(const Point& a, const Point& b, const Point& c)
        : at_{a, b, c},
          dx1_(b.x - a.x),
          dy1_(b.y - a.y),
          dx2_(c.x - a.x),
          dy2_(c.y - a.y),
          size_(dx1_ * dy2_ - dx2_ * dy1_),
          setup_(static_cast<std::uint64_t>(size_ < 0 ? -size_ : size_)) {
        // From the top to the bottom; of two that are as high, the left one is the top or the bottom.
        int top = 0;
        int bottom = 0;
        for (int i = 1; i < 3; i++) {
            if (at_[i].y < at_[top].y || (at_[i].y == at_[top].y && at_[i].x < at_[top].x))
                top = i;
            if (at_[i].y > at_[bottom].y || (at_[i].y == at_[bottom].y && at_[i].x < at_[bottom].x))
                bottom = i;
        }
        const int middle = 3 - top - bottom;
        const Point& t = at_[top];
        const Point& m = at_[middle];
        const Point& b2 = at_[bottom];
        across = middle;
        tall = 3 * (b2.y - t.y) > 1 << 17;
        from_right = (b2.x - t.x) * (m.y - t.y) - (b2.y - t.y) * (m.x - t.x) > 0 && m.y != t.y && m.y != b2.y;
        from_bottom = std::llabs(b2.x - m.x) > std::llabs(t.x - m.x);
        // A plane is right where it starts: at the leftmost corner, or at the rightmost.
        for (int i = 1; i < 3; i++) {
            const std::int64_t further = from_right ? at_[i].x - at_[anchor_].x : at_[anchor_].x - at_[i].x;
            if (further > 0 || (further == 0 && at_[i].y < at_[anchor_].y))
                anchor_ = i;
        }
    }
    Plane plane(std::int64_t a, std::int64_t b, std::int64_t c) const {
        std::int64_t nx = (b - a) * dy2_ - (c - a) * dy1_;
        std::int64_t ny = (c - a) * dx1_ - (b - a) * dx2_;
        if (size_ < 0) {
            nx = -nx;
            ny = -ny;
        }
        Plane p;
        p.x = static_cast<std::uint64_t>(setup_.slope(nx));
        p.y = static_cast<std::uint64_t>(setup_.slope(ny));
        const std::int64_t corners[3] = {a, b, c};
        const std::int64_t there = corners[anchor_];
        p.base = (static_cast<std::uint64_t>(there) << 14) - p.x * static_cast<std::uint64_t>(at_[anchor_].x) -
                 p.y * static_cast<std::uint64_t>(at_[anchor_].y);
        return p;
    }

    int across;        // the corner beside the longest side: neither the top nor the bottom one
    bool tall;         // 3 times its height does not fit in 17 bits
    bool from_right;   // its longest side is on the right; rows are drawn from there
    bool from_bottom;  // the first row is the lowest

private:
    std::array<Point, 3> at_;
    std::int64_t dx1_, dy1_, dx2_, dy2_, size_;
    Setup setup_;
    int anchor_ = 0;
};

// Numbers with one exponent for all, that of the largest, and 15 bits.
template <int N>
struct Fixed {
    explicit Fixed(const float (&v)[N]) {
        unsigned most = 0;
        for (const float f : v)
            most = std::max(most, exponent(f));
        const int up = most ? 14 - (static_cast<int>(most) - 127) : 0;
        for (int i = 0; i < N; i++) {
            const double d = std::ldexp(static_cast<double>(v[i]), up);
            if (std::fabs(d) < 32768) {
                n[i] = static_cast<int>(d);
            } else {
                n[i] = v[i] < 0 ? -32767 : 32767;
            }
        }
        one = std::ldexp(1.0f, -up);
    }
    int n[N]{};
    float one;
};

float float_of(int n, float one) { return cut(static_cast<float>(n) * one); }

// The place in the texture: u and v are for a whole texture, or for a texel in through mode.
void divide(const State& s, float su, float sv, float q, Fragment& f) {
    if (!(q > 0)) {
        f.u = f.v = 1 - 1.0f / 65536;  // the last texel
        return;
    }
    const float r = reciprocal(q);
    f.u = texture_coordinate(su, r);
    f.v = texture_coordinate(sv, r);
    if (s.through) {
        f.u /= static_cast<float>(s.levels[0]->full_width);
        f.v /= static_cast<float>(s.levels[0]->full_height);
    }
}

struct Coordinates {
    Coordinates(const State& s, const Slopes& slopes, const float (&u)[3], const float (&v)[3], const float (&q)[3]) {
        const float(*const all[3])[3] = {&u, &v, &q};
        for (int i = 0; i < 3; i++) {
            const Fixed<3> n(*all[i]);
            plane[i] = slopes.plane(n.n[0], n.n[1], n.n[2]);
            one[i] = n.one;
        }
        const double wide = s.through ? 1 : s.levels[0]->full_width;
        const double high = s.through ? 1 : s.levels[0]->full_height;
        gradient = static_cast<float>(std::max(plane[0].most() * one[0] * wide, plane[1].most() * one[1] * high));
    }
    float q(int x, int y) const { return float_of(plane[2].at(x, y), one[2]); }
    void at(const State& s, int x, int y, Fragment& f) const {
        divide(s, float_of(plane[0].at(x, y), one[0]), float_of(plane[1].at(x, y), one[1]), q(x, y), f);
    }
    Plane plane[3];
    float one[3]{};
    float gradient;
};

int whole(float v) { return static_cast<int>(v); }

// ---- primitives

std::uint64_t draw_triangle(const State& s, std::uint8_t* video, const Primitive& p, const Rect& area) {
    const Screen* v = p.v;
    const Slopes slopes({v[0].x, v[0].y}, {v[1].x, v[1].y}, {v[2].x, v[2].y});
    // For each corner the side across from it, as in the other way of drawing: a point on a left or a
    // top side belongs to the triangle.
    std::int64_t dx[3];
    std::int64_t dy[3];
    std::int64_t bias[3];
    for (int i = 0; i < 3; i++) {
        const Screen& a = v[(i + 1) % 3];
        const Screen& b = v[(i + 2) % 3];
        dx[i] = b.x - a.x;
        dy[i] = b.y - a.y;
        bias[i] = dy[i] < 0 || (dy[i] == 0 && dx[i] > 0) ? 0 : -1;
    }
    const auto side = [&](int i, int x, int y) {
        const Screen& a = v[(i + 1) % 3];
        return dx[i] * (std::int64_t{y} * 16 + 8 - a.y) - dy[i] * (std::int64_t{x} * 16 + 8 - a.x) + bias[i];
    };
    const auto covers = [&](int x, int y) {
        for (int i = 0; i < 3; i++) {
            int from = x;
            // Along the longest side of a very tall one the first of four pixels goes by the last.
            if (slopes.tall && i == slopes.across) {
                if (dy[i] < 0 && (x & 3) == 0) {
                    from += 3;
                } else if (dy[i] > 0 && (x & 3) == 3) {
                    from -= 3;
                }
            }
            if (side(i, from, y) < 0)
                return false;
        }
        return true;
    };

    const auto plane = [&](float Screen::* m) { return slopes.plane(whole(v[0].*m), whole(v[1].*m), whole(v[2].*m)); };
    const Plane z = plane(&Screen::z);
    const Plane fog = plane(&Screen::fog);
    const Plane color[4] = {plane(&Screen::r), plane(&Screen::g), plane(&Screen::b), plane(&Screen::a)};
    const Plane second[3] = {plane(&Screen::sr), plane(&Screen::sg), plane(&Screen::sb)};
    const bool detailed = wants_detail(s);
    std::uint64_t covered = 0;
    const auto run = [&](const Coordinates* coordinates) {
        Fragment f;
        for (int row = 0; row < area.bottom - area.top; row++) {
            const int y = slopes.from_bottom ? area.bottom - 1 - row : area.top + row;
            int four = std::numeric_limits<int>::min();
            bool inside = false;
            for (int n = 0; n < area.right - area.left; n++) {
                const int x = slopes.from_right ? area.right - 1 - n : area.left + n;
                if (!covers(x, y)) {
                    if (inside && !slopes.tall)
                        break;
                    continue;
                }
                inside = true;
                covered++;
                f.z = std::max(z.at(x, y), 0);
                for (int i = 0; i < 4; i++)
                    f.color[i] = std::clamp(color[i].at(x, y), 0, 255);
                if (s.specular) {
                    for (int i = 0; i < 3; i++)
                        f.second[i] = std::clamp(second[i].at(x, y), 0, 255);
                }
                if (s.fogged)
                    f.fog = std::clamp(fog.at(x, y), 0, 255);
                if (coordinates) {
                    coordinates->at(s, x, y, f);
                    if (detailed && x >> 2 != four) {
                        // Four pixels have one level: that of the second one drawn, or of the first there is.
                        four = x >> 2;
                        const int first = slopes.from_right ? 4 * four + 3 : 4 * four;
                        const int step = slopes.from_right ? -1 : 1;
                        int by = first + step;
                        for (int i = 0; i < 4 && !covers(by, y); i++)
                            by = first + i * step;
                        f.detail = detail_of(s, coordinates->gradient, coordinates->q(by, y));
                    }
                }
                pixel(s, video, x, y, f);
            }
        }
    };
    if (s.textured) {
        const Coordinates coordinates(s, slopes, {v[0].u, v[1].u, v[2].u}, {v[0].v, v[1].v, v[2].v},
                                      {v[0].q, v[1].q, v[2].q});
        run(&coordinates);
    } else {
        run(nullptr);
    }
    return covered;
}

void flat(Fragment& f, const Screen& v) {
    f.z = whole(v.z);
    f.fog = whole(v.fog);
    f.color[0] = whole(v.r);
    f.color[1] = whole(v.g);
    f.color[2] = whole(v.b);
    f.color[3] = whole(v.a);
    f.second[0] = whole(v.sr);
    f.second[1] = whole(v.sg);
    f.second[2] = whole(v.sb);
}

std::uint64_t draw_sprite(const State& s, std::uint8_t* video, const Primitive& p, const Rect& area) {
    const Screen* const v = p.v;
    const Screen& a = v[0];
    const Screen& b = v[1];
    Fragment f;
    flat(f, b);  // colour and depth are the second corner's
    // Fog of two kinds: the half beside a corner has that of the other corner.
    const int middle = (a.x + (b.x - a.x) / 2 + 7) >> 4;
    const auto run = [&](auto&& prepare) {
        for (int y = area.top; y < area.bottom; y++) {
            for (int x = area.left; x < area.right; x++) {
                f.fog = whole((x < middle) == (a.x < b.x) ? b.fog : a.fog);
                prepare(x, y);
                pixel(s, video, x, y, f);
            }
        }
    };
    if (s.textured) {
        // A triangle of three corners, each with its x from one vertex and its y from the other or the same.
        const bool turned = (a.x < b.x) != (a.y < b.y);
        const bool rises = a.x < b.x && a.y > b.y;
        const int left = a.x < b.x ? 0 : 1;
        const int right = 1 - left;
        const int top = a.y < b.y ? 0 : 1;
        const int bottom = 1 - top;
        const int from_x[3] = {left, right, rises ? right : left};
        const int from_y[3] = {rises ? bottom : top, top, bottom};
        Point at[3];
        float u[3];
        float w[3];
        float q[3];
        for (int i = 0; i < 3; i++) {
            at[i] = {v[from_x[i]].x, v[from_y[i]].y};
            u[i] = v[turned ? from_y[i] : from_x[i]].u;
            w[i] = v[turned ? from_x[i] : from_y[i]].v;
            q[i] = v[from_x[i]].q;
        }
        const Coordinates coordinates(s, Slopes(at[0], at[1], at[2]), u, w, q);
        const bool detailed = wants_detail(s);
        run([&](int x, int y) {
            coordinates.at(s, x, y, f);
            if (detailed)
                f.detail = detail_of(s, coordinates.gradient, coordinates.q(x, y));
        });
    } else {
        run([](int, int) {});
    }
    return std::uint64_t(area.right - area.left) * (area.bottom - area.top);
}

// Where along a line, 0 to 1, as a fraction.
struct Share {
    std::int64_t n = 0, of = 1;  // of above 0
};
bool before(const Share& a, const Share& b) { return a.n * b.of < b.n * a.of; }

// The diamond round the middle of a pixel. Of its rim the half to the top belongs to it, for a line that
// goes more across than down, or the half to the left; the corners between the halves do not.
bool in_diamond(std::int64_t dx, std::int64_t dy, bool flat_one) {
    const std::int64_t far = std::llabs(dx) + std::llabs(dy);
    return far < 8 || (far == 8 && (flat_one ? dy : dx) < 0);
}

// Whether a line from (ax, ay) that goes by (dx, dy) comes into the diamond round the origin.
bool meets_diamond(std::int64_t ax, std::int64_t ay, std::int64_t dx, std::int64_t dy, bool flat_one) {
    Share from{0, 1};
    Share to{1, 1};
    bool on_rim = false;
    for (int n = 0; n < 4; n++) {
        const std::int64_t u = n & 1 ? -1 : 1;
        const std::int64_t v = n & 2 ? -1 : 1;
        const std::int64_t left = 8 - (u * ax + v * ay);
        const std::int64_t step = u * dx + v * dy;  // inside while left > step * t
        if (step == 0) {
            if (left < 0)
                return false;
            on_rim = on_rim || left == 0;
        } else if (step > 0) {
            if (const Share t{left, step}; before(t, to))
                to = t;
        } else if (const Share t{-left, -step}; before(from, t)) {
            from = t;
        }
    }
    if (before(to, from))
        return false;
    if (before(from, to) && !on_rim)
        return true;
    // Only the rim: the half that counts?
    const std::int64_t a = flat_one ? ay : ax;
    const std::int64_t d = flat_one ? dy : dx;
    return a * from.of + d * from.n < 0 || a * to.of + d * to.n < 0;
}

std::uint64_t draw_line(const State& s, std::uint8_t* video, const Primitive& p, const Rect& area) {
    const Screen& a = p.v[0];
    const Screen& b = p.v[1];
    const std::int64_t dx = std::int64_t{b.x} - a.x;
    const std::int64_t dy = std::int64_t{b.y} - a.y;
    if (!dx && !dy)
        return 0;
    const bool flat_one = std::llabs(dx) > std::llabs(dy);
    const std::int64_t major = flat_one ? dx : dy;
    const std::int64_t minor = flat_one ? dy : dx;
    const std::int64_t start = flat_one ? a.x : a.y;
    const std::int64_t beside = flat_one ? a.y : a.x;
    const Setup setup(static_cast<std::uint64_t>(std::llabs(major)));
    const std::int64_t steps = std::llabs(major) / 16;

    struct Along {
        std::int64_t from, slope;
        int at(std::int64_t walk) const { return static_cast<int>((from * 16384 + slope * walk) >> 14); }
    };
    const auto along = [&](std::int64_t from, std::int64_t to) { return Along{from, setup.slope(to - from)}; };
    const auto channel = [&](float Screen::* m) { return along(whole(a.*m), whole(b.*m)); };
    const Along z = channel(&Screen::z);
    const Along color[4] = {channel(&Screen::r), channel(&Screen::g), channel(&Screen::b), channel(&Screen::a)};
    const Along second[3] = {channel(&Screen::sr), channel(&Screen::sg), channel(&Screen::sb)};
    const Fixed<2> u({a.u, b.u});
    const Fixed<2> v({a.v, b.v});
    const Fixed<2> q({a.q, b.q});
    const Along su = along(u.n[0], u.n[1]);
    const Along sv = along(v.n[0], v.n[1]);
    const Along sq = along(q.n[0], q.n[1]);
    const std::int64_t beside_slope = setup.slope(-16 * minor);  // for the smooth edges
    float gradient = 0;
    const bool detailed = wants_detail(s);
    if (detailed) {
        const double wide = s.through ? 1 : s.levels[0]->full_width;
        const double high = s.through ? 1 : s.levels[0]->full_height;
        gradient = static_cast<float>(std::max(std::fabs(static_cast<double>(su.slope)) * u.one * wide,
                                               std::fabs(static_cast<double>(sv.slope)) * v.one * high) *
                                      16 / 16384);
    }

    std::uint64_t covered = 0;
    Fragment f;
    const auto one = [&](int x, int y) {
        const std::int64_t cx = std::int64_t{x} * 16 + 8;
        const std::int64_t cy = std::int64_t{y} * 16 + 8;
        if (in_diamond(b.x - cx, b.y - cy, flat_one) ||
            !(in_diamond(a.x - cx, a.y - cy, flat_one) || meets_diamond(a.x - cx, a.y - cy, dx, dy, flat_one)))
            return;
        covered++;
        const std::int64_t center = flat_one ? cx : cy;
        const std::int64_t walk = major > 0 ? center - start : start - center;
        f.z = std::clamp(z.at(walk), 0, 65535);
        for (int i = 0; i < 4; i++)
            f.color[i] = std::clamp(color[i].at(walk), 0, 255);
        for (int i = 0; i < 3; i++)
            f.second[i] = std::clamp(second[i].at(walk), 0, 255);
        if (s.antialiased) {
            const std::int64_t off = ((16 * ((flat_one ? cy : cx) - beside)) * 16384 + beside_slope * walk) >> 14;
            f.color[3] = static_cast<int>(std::clamp<std::int64_t>(128 - std::llabs(off), 0, 255));
        }
        // By whole steps of a pixel for the fog, and for the texture in through mode.
        const std::int64_t n = std::max<std::int64_t>(steps, 1);
        const double share = std::clamp(static_cast<double>(walk) / static_cast<double>(std::llabs(major)), 0.0, 1.0);
        const std::int64_t i = std::clamp<std::int64_t>(std::llround(share * static_cast<double>(steps)), 0, steps);
        f.fog = static_cast<int>((whole(a.fog) * (n - i) + whole(b.fog) * i) / n);
        if (s.textured) {
            if (s.through) {
                const float t = static_cast<float>(i) / static_cast<float>(n);
                f.u = (a.u + (b.u - a.u) * t) / static_cast<float>(s.levels[0]->full_width);
                f.v = (a.v + (b.v - a.v) * t) / static_cast<float>(s.levels[0]->full_height);
            } else {
                divide(s, float_of(su.at(walk), u.one), float_of(sv.at(walk), v.one), float_of(sq.at(walk), q.one), f);
            }
            if (detailed)
                f.detail = detail_of(s, gradient, float_of(sq.at(walk), q.one));
        }
        pixel(s, video, x, y, f);
    };
    // The pixels it goes by, from its start to its end, and those beside them.
    const int low = flat_one ? area.left : area.top;
    const int high = flat_one ? area.right : area.bottom;
    for (int m = 0; m < high - low; m++) {
        const int at = major > 0 ? low + m : high - 1 - m;
        const double t =
            std::clamp((at * 16.0 + 8 - static_cast<double>(start)) / static_cast<double>(major), 0.0, 1.0);
        const int middle =
            static_cast<int>(std::floor((static_cast<double>(beside) + t * static_cast<double>(minor)) / 16));
        for (int other = middle - 1; other <= middle + 1; other++) {
            const int x = flat_one ? at : other;
            const int y = flat_one ? other : at;
            if (x >= area.left && x < area.right && y >= area.top && y < area.bottom)
                one(x, y);
        }
    }
    return covered;
}

std::uint64_t draw_point(const State& s, std::uint8_t* video, const Primitive& p, const Rect& area) {
    const Screen& v = p.v[0];
    Fragment f;
    flat(f, v);
    if (s.textured) {
        const Fixed<1> u({v.u});
        const Fixed<1> w({v.v});
        const Fixed<1> q({v.q});
        const float one = float_of(q.n[0], q.one);
        divide(s, float_of(u.n[0], u.one), float_of(w.n[0], w.one), one, f);
        if (s.level_mode != 0 && wants_detail(s))  // it has no gradient
            f.detail = detail_of(s, 0, one);
    }
    pixel(s, video, area.left, area.top, f);
    return 1;
}

}  // namespace

Rect exact_reach(const Primitive& p) {
    const Screen* v = p.v;
    switch (p.kind) {
    case Primitive::Kind::point: return {v[0].x >> 4, v[0].y >> 4, (v[0].x >> 4) + 1, (v[0].y >> 4) + 1};
    case Primitive::Kind::line:  // a start on a rim belongs to the pixel beside it
        return {(std::min(v[0].x, v[1].x) >> 4) - 1, (std::min(v[0].y, v[1].y) >> 4) - 1,
                (std::max(v[0].x, v[1].x) >> 4) + 2, (std::max(v[0].y, v[1].y) >> 4) + 2};
    case Primitive::Kind::sprite: {
        if (v[0].x == v[1].x || v[0].y == v[1].y)
            return {0, 0, 0, 0};
        const bool rises = v[0].x < v[1].x && v[0].y > v[1].y;
        return {(std::min(v[0].x, v[1].x) + 6) >> 4, (std::min(v[0].y, v[1].y) + (rises ? 6 : 7)) >> 4,
                (std::max(v[0].x, v[1].x) + 7) >> 4, (std::max(v[0].y, v[1].y) + 7) >> 4};
    }
    default: {
        const auto [top, bottom] = std::minmax({v[0].y, v[1].y, v[2].y});
        const auto [left, right] = std::minmax({v[0].x, v[1].x, v[2].x});
        const int more = 3 * (std::int64_t{bottom} - top) > 1 << 17 ? 3 : 0;
        return {((left + 7) >> 4) - more, (top + 7) >> 4, ((right - 8) >> 4) + 1 + more, ((bottom - 8) >> 4) + 1};
    }
    }
}

std::uint64_t exact_draw(const State& s, std::uint8_t* video, const Primitive& p, const Rect& area) {
    if (empty(area))
        return 0;
    switch (p.kind) {
    case Primitive::Kind::triangle: return draw_triangle(s, video, p, area);
    case Primitive::Kind::sprite: return draw_sprite(s, video, p, area);
    case Primitive::Kind::line: return draw_line(s, video, p, area);
    default: return draw_point(s, video, p, area);
    }
}

}  // namespace vitaemu::ge_draw
