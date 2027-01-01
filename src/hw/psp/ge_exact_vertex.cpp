// Vertices as a PSP works them out, bit for bit where that is known (--psp-exact): the engine's own
// numbers of 16 bits, in the order in which it takes them. The rules are those that PPSSPP's authors
// measured on a PSP: https://www.ppsspp.org/docs/psp-hardware/gpu/ (ge-vertex-pipeline, lighting,
// curves) and the comments of GPU/Software and GPU/Common/SplineCommon.cpp in its source. What no
// measurement says is listed in docs/hardware/psp.md, "Exactly".
#include <algorithm>
#include <cmath>
#include <iterator>
#include <string>
#include <type_traits>

#include "hw/psp/ge_exact.h"
#include "hw/psp/ge_pixel.h"
#include "hw/psp/ge_vertex.h"

namespace vitaemu {

namespace cmd = ge::cmd;
using ge::Clip;
using ge::component;
using ge::kCurveType;
using ge::kMostVertices;
using ge::Primitive;
using ge::Screen;
using ge::size_of;
using ge::Source;
using ge_exact::add;
using ge_exact::bits;
using ge_exact::cut;
using ge_exact::dot;
using ge_exact::exponent;
using ge_exact::exponent_register;
using ge_exact::finite;
using ge_exact::normalize;
using ge_exact::power;
using ge_exact::product;
using ge_exact::reciprocal;
using ge_exact::root;
using ge_exact::scaled;
using ge_exact::sum;
using ge_exact::Term;
using ge_exact::term;
using ge_exact::times;

namespace {

// The engine's space ends half a sixteenth of a pixel before 4096.
constexpr float kSpace = 4095.96875f;

// One number of a row of three or four times a matrix of `wide` columns; the last row is where it starts.
float through_matrix(const float* m, int wide, int column, const float* v, bool place) {
    return sum({term(v[0], m[column]), term(v[1], m[wide + column]), term(v[2], m[2 * wide + column]),
                place ? term(1, m[3 * wide + column]) : Term{}});
}

// First by `a`, of three columns, then by `b`.
void combine(const float* a, const float* b, int wide, float* out) {
    for (int row = 0; row < 4; row++) {
        for (int column = 0; column < wide; column++)
            out[wide * row + column] = through_matrix(b, wide, column, &a[3 * row], row == 3);
    }
}

void color_of(std::uint32_t word, int* out, int count = 3) {
    for (int i = 0; i < count; i++)
        out[i] = static_cast<int>(word >> (8 * i) & 0xFF);
}

bool negative(float v) { return bits(v) >> 31; }
bool nothing(const float* v) { return v[0] == 0 && v[1] == 0 && v[2] == 0; }

// 0 to 255, from how far away a vertex is.
int fog_of(float z, float end, float slope) {
    if (!finite(end))
        return slope == 0 || negative(end) != negative(slope) ? 0 : 255;
    const float f = finite(slope) ? product(sum(z, end), slope) : (z + end) * std::copysign(262144.0f, slope);
    if (negative(f) || f < 1.0f / 256)
        return 0;
    return f < 1 ? static_cast<int>(256 * f) : 255;
}

int whole(float v) { return static_cast<int>(v); }

// 1, -1, or 0 (also for no number).
int sign_of(float v) { return static_cast<int>(v > 0) - static_cast<int>(v < 0); }

}  // namespace

// ---- reading

Source Ge::exact_fetch(const Format& f, const std::uint8_t* bytes) {
    const auto decode = [&](const std::uint8_t* p) {
        Source s;
        for (unsigned i = 0; i < f.weights; i++)
            s.weight[i] = cut(component(p + i * size_of(f.weight), f.weight, false, false));
        if (f.texture) {
            for (int i = 0; i < 2; i++)
                s.uv[i] = cut(component(p + f.at_texture + i * size_of(f.texture), f.texture, false, f.through));
        }
        if (f.color) {
            std::uint32_t v = 0;
            std::memcpy(&v, p + f.at_color, f.color == 7 ? 4 : 2);
            v = ge_draw::widen_pixel(v, f.color - 4) | (f.color == 4 ? 0xFF000000 : 0);
            for (int i = 0; i < 4; i++)
                s.color[i] = static_cast<float>(v >> (8 * i) & 0xFF);
        }
        if (f.normal) {
            for (int i = 0; i < 3; i++)
                s.normal[i] = cut(component(p + f.at_normal + i * size_of(f.normal), f.normal, true, false));
        }
        // In through mode x and y are pixels, z is an unsigned depth, and 8 bits are read as nothing.
        if (f.position && !(f.through && f.position == 1)) {
            for (int i = 0; i < 3; i++) {
                s.position[i] = cut(component(p + f.at_position + i * size_of(f.position), f.position,
                                              !(f.through && i == 2), f.through));
            }
        }
        return s;
    };
    Source s;
    if (f.morphs == 1 || f.through) {
        s = decode(bytes);
    } else {
        for (unsigned m = 0; m < f.morphs; m++) {
            const Source one = decode(bytes + m * f.size);
            const float k = value(cmd::weight0 + m);
            const auto more = [&](auto& to, const auto& from) {
                for (std::size_t i = 0; i < std::size(to); i++)
                    to[i] = sum(to[i], product(from[i], k));
            };
            more(s.weight, one.weight);
            more(s.uv, one.uv);
            more(s.color, one.color);
            more(s.normal, one.normal);
            more(s.position, one.position);
        }
        for (float& c : s.color)
            c = std::clamp(std::floor(c), 0.0f, 255.0f);
    }
    if (f.weights && !f.through) {
        float p[3] = {};
        float n[3] = {};
        for (unsigned b = 0; b < f.weights; b++) {
            const float w = s.weight[b];
            if (w == 0)
                continue;
            for (int c = 0; c < 3; c++) {
                const float* bone = &bone_[12 * b + c];
                p[c] = sum(p[c], product(w, bone[9]));
                for (int j = 0; j < 3; j++) {
                    const float e = product(w, bone[3 * j]);
                    p[c] = sum(p[c], product(s.position[j], e));
                    n[c] = sum(n[c], product(s.normal[j], e));
                }
            }
        }
        std::copy_n(p, 3, s.position);
        std::copy_n(n, 3, s.normal);
    }
    // What a vertex does not say is what the last one said, in whatever drawing that was.
    if (f.texture) {
        std::copy_n(s.uv, 2, carried_uv_.begin());
    } else {
        std::copy_n(carried_uv_.begin(), 2, s.uv);
    }
    if (f.normal) {
        std::copy_n(s.normal, 3, carried_normal_.begin());
    } else {
        std::copy_n(carried_normal_.begin(), 3, s.normal);
    }
    if (!f.color) {
        const std::uint32_t color = arg(cmd::mac) | arg(cmd::maa) << 24;
        for (int i = 0; i < 4; i++)
            s.color[i] = static_cast<float>(color >> (8 * i) & 0xFF);
    }
    return s;
}

// ---- what all vertices of a drawing have in common

struct Ge::Exact {
    struct Light {
        bool on = false, gleams = false, powered = false;
        unsigned type = 0;
        float toward[3]{};  // a light that is far away: where, to length 1
        float from[3]{};    // another: its place, less where the model is
        float fall[3]{}, axis[3]{}, axis_root = 0, exponent = 0, cutoff = 0;
        int ambient[3]{}, diffuse[3]{}, specular[3]{};
    };

    explicit Exact(const Ge& ge, bool colored);
    Clip vertex(const Source& s, bool generated) const;
    float toward(const Light& l, const float* position, float* out, float* square) const;  // returns how far
    void light(const float* position, const float* normal, float normal_root, Clip& out) const;

    const Ge& ge;
    const float* world;
    float view[12]{}, clip[16]{};  // from the model to there
    float eye[3]{};                // where it looks from, in the world: far away
    Light lights[4];
    int emissive[3]{}, global[4]{}, ambient[4]{}, diffuse[3]{}, specular[3]{};
    float shininess;
    unsigned from_vertex, mapping, map_from;
    bool lit, separate, reversed;
};

Ge::Exact::Exact(const Ge& g, bool colored) : ge(g), world(g.world_.data()) {
    combine(world, g.view_.data(), 3, view);
    combine(view, g.proj_.data(), 4, clip);
    for (int i = 0; i < 3; i++)
        eye[i] = g.view_[2 + 3 * i];
    if (normalize(eye) == 0) {
        eye[0] = eye[1] = 0;
        eye[2] = 1;
    }
    lit = g.on(cmd::lte);
    separate = g.on(cmd::lmode);
    reversed = g.on(cmd::nrev);
    from_vertex = colored ? g.arg(cmd::material) & 7 : 0;
    mapping = g.arg(cmd::tmap) & 3;
    map_from = g.arg(cmd::tmap) >> 8 & 3;
    color_of(g.arg(cmd::mec), emissive);
    color_of(g.arg(cmd::ac), global);
    global[3] = static_cast<int>(g.arg(cmd::aa) & 0xFF);
    color_of(g.arg(cmd::mac), ambient);
    ambient[3] = static_cast<int>(g.arg(cmd::maa) & 0xFF);
    color_of(g.arg(cmd::mdc), diffuse);
    color_of(g.arg(cmd::msc), specular);
    shininess = exponent_register(g.value(cmd::mk));
    for (unsigned n = 0; n < 4; n++) {
        Light& l = lights[n];
        l.on = lit && g.on(cmd::le0 + n);
        const unsigned kind = g.arg(cmd::ltype0 + n);
        const unsigned compute = kind & 3;
        const bool mapped = mapping == 2 && ((g.arg(cmd::tshade) & 3) == n || (g.arg(cmd::tshade) >> 8 & 3) == n);
        l.type = kind >> 8 & 3;
        if ((l.on || mapped) && (compute == 3 || l.type == 3))
            throw GeUnknown("a light of type " + std::to_string(kind));
        l.gleams = compute == 1;
        l.powered = compute == 2;
        bool odd = false;
        for (unsigned i = 0; i < 3; i++) {
            l.toward[i] = g.value(cmd::lx0 + 3 * n + i);
            l.from[i] = sum(l.toward[i], -world[9 + i]);
            l.axis[i] = g.value(cmd::ldx0 + 3 * n + i);
            odd = odd || !finite(l.axis[i]);
            l.fall[i] = g.value(cmd::lka0 + 3 * n + i);
        }
        normalize(l.toward);
        if (odd) {
            for (float& a : l.axis)
                a = finite(a) ? 0 : std::copysign(1.0f, a);
        }
        const float square = dot(l.axis, l.axis);
        l.axis_root = square > 0 && finite(square) ? root(square) : 0;
        l.exponent = exponent_register(g.value(cmd::lks0 + n));
        l.cutoff = g.value(cmd::lko0 + n);
        if (l.cutoff != l.cutoff && negative(l.cutoff))
            l.cutoff = 0;
        color_of(g.arg(cmd::lac0 + 3 * n), l.ambient);
        color_of(g.arg(cmd::lac0 + 3 * n + 1), l.diffuse);
        color_of(g.arg(cmd::lac0 + 3 * n + 2), l.specular);
    }
}

// The place of the vertex in the world is never made: only what it is from the light.
float Ge::Exact::toward(const Light& l, const float* position, float* out, float* square) const {
    for (int c = 0; c < 3; c++) {
        out[c] = sum({term(-position[0], world[c]), term(-position[1], world[3 + c]), term(-position[2], world[6 + c]),
                      term(1, l.from[c])});
    }
    *square = dot(out, out);
    const float far = normalize(out);
    if (far == 0) {
        out[0] = out[1] = 0;
        out[2] = 1;
    }
    return far;
}

void Ge::Exact::light(const float* position, const float* normal, float normal_root, Clip& out) const {
    int own[4];
    int first[3];
    int second[3] = {};
    for (int i = 0; i < 4; i++)
        own[i] = whole(out.f[Clip::r + i]);
    const int* const a = from_vertex & 1 ? own : ambient;
    const int* const d = from_vertex & 2 ? own : diffuse;
    const int* const s = from_vertex & 4 ? own : specular;
    for (int i = 0; i < 3; i++)
        first[i] = emissive[i] + times(a[i], global[i]);
    for (const Light& l : lights) {
        if (!l.on)
            continue;
        float to[3] = {l.toward[0], l.toward[1], l.toward[2]};
        float fall = 1;
        float spot = 1;
        if (l.type) {
            float square;
            const float far = toward(l, position, to, &square);
            const float by = sum({term(l.fall[0], 1), term(l.fall[1], far), term(l.fall[2], square)});
            fall = by > 0 ? std::clamp(reciprocal(by), 0.0f, 1.0f) : 0;
        }
        if (l.type == 2) {
            const float along = product(dot(l.axis, to), l.axis_root);
            spot = along >= l.cutoff ? power(along, l.exponent) : 0;
            if (!(spot >= 0))
                spot = 0;
        }
        const auto here = [&](int color) { return scaled(scaled(color, fall), spot); };
        float facing = product(dot(to, normal), normal_root);
        if (l.powered)
            facing = power(facing, shininess);
        for (int i = 0; i < 3; i++)
            first[i] += here(times(l.ambient[i], a[i])) + here(scaled(times(l.diffuse[i], d[i]), facing));
        if (l.gleams && facing >= 0) {
            float half[3];
            for (int i = 0; i < 3; i++)
                half[i] = sum(to[i], eye[i]);
            if (normalize(half) == 0) {
                half[0] = half[1] = 0;
                half[2] = 1;
            }
            const float gleam = power(product(dot(half, normal), normal_root), shininess);
            if (gleam > 0) {
                for (int i = 0; i < 3; i++)
                    second[i] += here(scaled(times(l.specular[i], s[i]), gleam));
            }
        }
    }
    for (int i = 0; i < 3; i++) {
        out.f[Clip::r + i] = static_cast<float>(std::clamp(first[i] + (separate ? 0 : second[i]), 0, 255));
        out.f[Clip::sr + i] = static_cast<float>(separate ? std::clamp(second[i], 0, 255) : 0);
    }
    out.f[Clip::a] = static_cast<float>(times(a[3], global[3]));
}

// `generated`: the normal is that of a curve, which is taken as it is.
Clip Ge::Exact::vertex(const Source& s, bool generated) const {
    Clip out;
    for (int c = 0; c < 4; c++)
        out.f[Clip::x + c] = through_matrix(clip, 4, c, s.position, true);
    std::copy_n(s.color, 4, &out.f[Clip::r]);

    float normal[3] = {s.normal[0], s.normal[1], s.normal[2]};
    if (!generated) {
        if (nothing(normal))
            std::fill_n(normal, 3, static_cast<float>(ge.zero_normal_));
        if (reversed) {
            for (float& n : normal)
                n = -n;
        }
    }
    // Its length is only taken off what comes of it.
    float turned[3];
    float turned_root = 1;
    if (lit || mapping == 2) {
        for (int c = 0; c < 3; c++)
            turned[c] = through_matrix(world, 3, c, normal, false);
        const float square = dot(turned, turned);
        if (square > 0 && finite(square)) {
            turned_root = root(square);
        } else if (square != 0) {
            turned[0] = turned[1] = 0;
            turned[2] = 1;
        }
    }
    if (lit)
        light(s.position, turned, turned_root, out);

    float& u = out.f[Clip::u];
    float& v = out.f[Clip::v];
    float& q = out.f[Clip::q];
    q = 1;
    switch (mapping) {
    case 1: {  // a matrix over a chosen part of the vertex
        float in[3] = {s.position[0], s.position[1], s.position[2]};
        if (map_from == 1) {
            in[0] = s.uv[0];
            in[1] = s.uv[1];
            in[2] = 0;
        } else if (map_from) {
            std::copy_n(normal, 3, in);
            if (map_from == 2)
                normalize(in);
        }
        const float* m = ge.tgen_.data();
        u = through_matrix(m, 3, 0, in, true);
        v = through_matrix(m, 3, 1, in, true);
        q = through_matrix(m, 3, 2, in, true);
        break;
    }
    case 2:  // what two lights see of the normal: an environment map
        for (int i = 0; i < 2; i++) {
            const Light& l = lights[ge.arg(cmd::tshade) >> (8 * i) & 3];
            float to[3] = {l.toward[0], l.toward[1], l.toward[2]};
            float square;
            if (l.type)
                toward(l, s.position, to, &square);
            if (l.gleams) {
                for (int c = 0; c < 3; c++)
                    to[c] = sum(to[c], eye[c]);
                normalize(to);
            }
            (i ? v : u) = sum(product(dot(to, turned), turned_root), 1) / 2;
        }
        break;
    default:
        u = sum(product(s.uv[0], ge.value(cmd::su)), ge.value(cmd::tu));
        v = sum(product(s.uv[1], ge.value(cmd::sv)), ge.value(cmd::tv));
        break;
    }
    out.f[Clip::fog] = static_cast<float>(
        fog_of(through_matrix(view, 3, 2, s.position, true), ge.value(cmd::fog1), ge.value(cmd::fog2)));
    return out;
}

Clip Ge::exact_place(const Format& f, const Source& s) const { return Exact(*this, f.color != 0).vertex(s, false); }

// ---- to the screen

// False for one that is outside the engine's space.
bool Ge::exact_project(const Clip& c, Screen& out) const {
    const float w = cut(c.f[Clip::w]);
    const float r = reciprocal(w);
    float at[3];
    for (unsigned i = 0; i < 3; i++) {
        const float from = c.f[Clip::x + i];
        const float scale = value(cmd::sx + i);
        const float centre = value(cmd::tx + i);
        at[i] = finite(w) && finite(from) && exponent(w) ? ge_exact::add(product(product(from, r), scale), centre)
                                                         : from * scale / w + centre;
    }
    const bool held = on(cmd::cle);
    if (!(at[0] >= 0 && at[1] >= 0 && at[1] < kSpace && (held ? at[0] < kSpace : at[0] <= kSpace)))
        return false;
    if (held) {
        at[2] = at[2] >= 0 ? std::min(at[2], 65535.0f) : 0;
    } else if (!(at[2] >= 0 && at[2] < 65536)) {
        return false;
    }
    out.x = whole(at[0] * 16) - static_cast<int>(arg(cmd::offsetx) & 0xFFFF);
    out.y = whole(at[1] * 16) - static_cast<int>(arg(cmd::offsety) & 0xFFFF);
    out.z = std::floor(at[2]);
    out.iw = r;
    out.r = c.f[Clip::r];
    out.g = c.f[Clip::g];
    out.b = c.f[Clip::b];
    out.a = c.f[Clip::a];
    out.sr = c.f[Clip::sr];
    out.sg = c.f[Clip::sg];
    out.sb = c.f[Clip::sb];
    out.fog = c.f[Clip::fog];
    // What goes straight across the screen is already divided.
    out.u = product(c.f[Clip::u], r);
    out.v = product(c.f[Clip::v], r);
    out.q = (arg(cmd::tmap) & 3) == 1 ? product(c.f[Clip::q], r) : r;
    return true;
}

namespace {

Screen through_screen(const Source& s) {
    static constexpr float kFar = 32767;  // what 16 bits reach
    const auto place = [](float v) { return whole((v >= -kFar ? std::min(v, kFar) : -kFar) * 16); };
    Screen out;
    out.x = place(s.position[0]);
    out.y = place(s.position[1]);
    out.z = s.position[2] >= 0 ? std::floor(std::min(s.position[2], 65535.0f)) : 0;
    out.r = s.color[0];
    out.g = s.color[1];
    out.b = s.color[2];
    out.a = s.color[3];
    out.u = s.uv[0];
    out.v = s.uv[1];
    return out;
}

// Which of the six sides of what is seen a vertex is outside of.
unsigned outside(const Clip& c) {
    const float w = c.f[Clip::w];
    unsigned sides = 0;
    for (int i = 0; i < 3; i++)
        sides |= (c.f[Clip::x + i] > w ? 1u : 0u) << (2 * i) | (-c.f[Clip::x + i] > w ? 2u : 0u) << (2 * i);
    return sides;
}

bool behind(const Clip& c) { return c.f[Clip::z] < -c.f[Clip::w]; }  // of the near plane

// Colours and fog between two vertices are taken in 256 steps.
void mix_bytes(const Clip& a, const Clip& b, float t, Clip& out) {
    // NOLINTNEXTLINE(bugprone-incorrect-roundings): std::lround differs just below a half
    const int part = static_cast<int>(std::clamp(t, 0.0f, 1.0f) * 256 + 0.5f);
    for (const int i : {Clip::r, Clip::g, Clip::b, Clip::a, Clip::sr, Clip::sg, Clip::sb, Clip::fog})
        out.f[i] = static_cast<float>((whole(a.f[i]) * (256 - part) + whole(b.f[i]) * part) >> 8);
}

// Where the side from a vertex in front of the near plane to one behind it goes through.
Clip near_plane(const Clip& in, const Clip& out) {
    const float far = add(in.f[Clip::z], in.f[Clip::w]);
    const float t = product(far, reciprocal(sum(far, -add(out.f[Clip::z], out.f[Clip::w]))));
    Clip c;
    for (const int i : {Clip::x, Clip::y, Clip::z, Clip::w, Clip::u, Clip::v, Clip::q})
        c.f[i] = sum(product(t, sum(out.f[i], -in.f[i])), in.f[i]);
    mix_bytes(in, out, t, c);
    return c;
}

// The same for a line, which PPSSPP does in ordinary floats: how the engine does it is not known.
Clip line_plane(const Clip& a, const Clip& b, float t) {
    Clip c;
    for (int i = 0; i < Clip::count; i++)
        c.f[i] = a.f[i] + (b.f[i] - a.f[i]) * t;
    mix_bytes(a, b, t, c);
    return c;
}

template <class T>
void take_color(T& to, const T& from);
template <>
void take_color(Clip& to, const Clip& from) {
    std::copy_n(&from.f[Clip::r], Clip::u - Clip::r, &to.f[Clip::r]);
}
template <>
void take_color(Screen& to, const Screen& from) {
    to.r = from.r;
    to.g = from.g;
    to.b = from.b;
    to.a = from.a;
    to.sr = from.sr;
    to.sg = from.sg;
    to.sb = from.sb;
}

}  // namespace

void Ge::exact_triangle(const Clip (&v)[3], unsigned cull) {
    if (outside(v[0]) & outside(v[1]) & outside(v[2]))
        return;
    const bool clip = on(cmd::cle);
    Screen s[3];
    int hidden = 0;
    int last_hidden = 0;
    int below = 0;
    for (int i = 0; i < 3; i++) {
        if (!clip && !(v[i].f[Clip::w] > 0))
            return;
        below += v[i].f[Clip::w] < 0 ? 1 : 0;
        if (clip && behind(v[i])) {
            hidden++;
            last_hidden = i;
        } else if (!exact_project(v[i], s[i])) {
            return;
        }
    }
    if (below == 3 || hidden == 3)
        return;
    if (!hidden) {
        triangle(s[0], s[1], s[2], cull);
        return;
    }
    // Two new corners on the near plane. What is left of three corners is a triangle, or two.
    Screen a;
    Screen b;
    if (hidden == 1) {
        const int o = last_hidden;
        const int p = (o + 2) % 3;
        const int n = (o + 1) % 3;
        const bool a_good = exact_project(near_plane(v[p], v[o]), a);
        const bool b_good = exact_project(near_plane(v[n], v[o]), b);
        if (a_good && b_good)
            triangle(s[p], a, b, cull);
        if (b_good)
            triangle(s[p], b, s[n], cull);
    } else {
        const auto i = static_cast<int>(std::ranges::find_if_not(v, behind) - v);  // the one in front
        const int n = (i + 1) % 3;
        const int p = (i + 2) % 3;
        if (exact_project(near_plane(v[i], v[n]), a) && exact_project(near_plane(v[i], v[p]), b))
            triangle(s[i], a, b, cull);
    }
}

// `patched`: they are a curve's, which has its own switch for culling.
void Ge::exact_assemble(const Format& f, const std::vector<Source>& source, const std::vector<std::uint32_t>& order,
                        unsigned type, bool patched) {
    if (order.empty() || !f.position)
        return;
    if (type > 6)
        throw GeUnknown("primitive type " + std::to_string(type));
    if (type >= 3 && on(cmd::aae))
        throw GeUnknown("drawing other things than lines with antialiasing");
    const std::uint32_t number = make_state(f.through);
    const bool flat = !on(cmd::shade);
    const bool clipped = on(cmd::cle);
    // In through mode too, only not when clearing.
    unsigned cull = 0;
    if ((patched ? on(cmd::pce) : on(cmd::bce)) && !on(cmd::cmode))
        cull = arg(cmd::cull) & 1 ? 1 : 2;
    if (cull && patched && !on(cmd::pface))  // a curve's triangles go round the other way
        cull = 3 - cull;

    std::vector<Screen> screen;
    std::vector<Clip> clip;
    if (f.through) {
        for (const Source& s : source)
            screen.push_back(through_screen(s));
    } else {
        const Exact exact(*this, f.color != 0);
        for (const Source& s : source)
            clip.push_back(exact.vertex(s, patched));
    }
    const auto primitive = [&](Primitive::Kind kind) {
        Primitive p;
        p.kind = kind;
        p.state = number;
        return p;
    };
    // `colored`: the vertex whose colour the whole triangle has with flat shading.
    const auto draw = [&](std::uint32_t i, std::uint32_t j, std::uint32_t k, std::uint32_t colored) {
        const auto corners = [&](const auto& from, auto& v) {
            v[0] = from[i];
            v[1] = from[j];
            v[2] = from[k];
            if (flat) {
                for (auto& one : v)
                    take_color(one, from[colored]);
            }
        };
        if (f.through) {
            Screen v[3];
            corners(screen, v);
            triangle(v[0], v[1], v[2], cull);
        } else {
            Clip v[3];
            corners(clip, v);
            exact_triangle(v, cull);
        }
    };

    const std::size_t count = order.size();
    switch (type) {
    case 0:  // points
        for (const std::uint32_t n : order) {
            Primitive p = primitive(Primitive::Kind::point);
            if (f.through) {
                p.v[0] = screen[n];
            } else if (outside(clip[n]) || !exact_project(clip[n], p.v[0])) {
                continue;
            }
            add(p);
        }
        break;
    case 1:  // lines
    case 2:  // a strip of lines
        for (std::size_t n = 0; n + 1 < count; n += type == 1 ? 2 : 1) {
            Primitive p = primitive(Primitive::Kind::line);
            if (f.through) {
                p.v[0] = screen[order[n]];
                p.v[1] = screen[order[n + 1]];
                if (flat)
                    take_color(p.v[0], p.v[1]);
            } else {
                Clip a = clip[order[n]];
                Clip b = clip[order[n + 1]];
                if (outside(a) & outside(b))
                    continue;
                if (flat)
                    take_color(a, b);
                if (clipped) {
                    const auto far = [](const Clip& c) { return c.f[Clip::z] + c.f[Clip::w]; };
                    if (behind(a))
                        a = line_plane(b, a, far(b) / (far(b) - far(a)));
                    if (behind(b))
                        b = line_plane(b, a, far(b) / (far(b) - far(a)));
                } else if (!(a.f[Clip::w] > 0 && b.f[Clip::w] > 0)) {
                    continue;
                }
                if (!exact_project(a, p.v[0]) || !exact_project(b, p.v[1]))
                    continue;
            }
            add(p);
        }
        break;
    case 3:
        for (std::size_t n = 0; n + 2 < count; n += 3)
            draw(order[n], order[n + 1], order[n + 2], order[n + 2]);
        break;
    case 4:  // a strip: every other triangle is taken from its end
        for (std::size_t n = 2; n < count; n++)
            draw(order[n & 1 ? n : n - 2], order[n - 1], order[n & 1 ? n - 2 : n], order[n]);
        break;
    case 5:  // a fan
        for (std::size_t n = 2; n < count; n++)
            draw(order[0], order[n - 1], order[n], order[n]);
        break;
    default:  // sprites: a rectangle from two corners
        for (std::size_t n = 0; n + 1 < count; n += 2) {
            Primitive p = primitive(Primitive::Kind::sprite);
            if (f.through) {
                p.v[0] = screen[order[n]];
                p.v[1] = screen[order[n + 1]];
            } else {
                const Clip& a = clip[order[n]];
                const Clip& b = clip[order[n + 1]];
                if ((outside(a) & outside(b)) || !(a.f[Clip::w] > 0 && b.f[Clip::w] > 0) || !exact_project(a, p.v[0]) ||
                    !exact_project(b, p.v[1]))
                    continue;
                if (states_.back().textured && (arg(cmd::tmap) & 3) == 1) {
                    // With a texture matrix it is two triangles. All but the texture is the second corner's.
                    const Screen& s = p.v[0];
                    const Screen& t = p.v[1];
                    const auto corner = [&](bool x, bool y) {
                        // Turned over in one direction only, the other two corners change their textures.
                        const bool other = x != y && (s.x < t.x) != (s.y < t.y);
                        const Clip& across = x != other ? b : a;
                        const Clip& down = y != other ? b : a;
                        Screen c = t;
                        c.x = (x ? t : s).x;
                        c.y = (y ? t : s).y;
                        c.u = product(across.f[Clip::u], t.iw);
                        c.q = product(across.f[Clip::q], t.iw);
                        c.v = product(down.f[Clip::v], t.iw);
                        return c;
                    };
                    triangle(corner(false, false), corner(false, true), corner(true, false), 0);
                    triangle(corner(true, false), corner(false, true), corner(true, true), 0);
                    continue;
                }
            }
            add(p);
        }
        break;
    }
}

// ---- curves

namespace {

// Between two numbers: at `k` of 256, in whole numbers of 16 bits at the larger one's exponent.
float between(float a, float b, int k) {
    if (k == 0 || k == 256)
        return k ? b : a;
    const int highest = static_cast<int>(std::max(exponent(a), exponent(b)));
    if (!highest)
        return 0;
    const auto whole_at = [&](float v) {
        const int low = highest - static_cast<int>(exponent(v));
        if (!exponent(v) || low >= 16)
            return 0;
        const int m = static_cast<int>(((bits(v) & 0x7FFFFF) | 0x800000) >> (low + 8));
        return negative(v) ? -m : m;
    };
    const int from = whole_at(a);
    const int to = whole_at(b);
    return static_cast<float>(std::ldexp(static_cast<double>(from + ((to - from) * k >> 8)), highest - 127 - 15));
}

int between(int a, int b, int k) { return a + ((b - a) * k >> 8); }

// `step` of `steps`, in 1/256: from the nearer end.
int part_of(unsigned step, unsigned steps) {
    return static_cast<int>(2 * step <= steps ? 256 * step / steps : 256 - 256 * (steps - step) / steps);
}

// A point of a curve: from which control point on, and how the four are mixed, two by two, to one.
struct Place {
    unsigned first = 0;
    int part[6] = {};
    float along = 0;  // in patches
};

template <class T>
struct Mixed {
    T before, after, point;  // the last mix is of the first two
};

template <class T, class Get>
Mixed<T> along(const Place& p, const Get& get) {
    const T c0 = get(0);
    const T c1 = get(1);
    const T c2 = get(2);
    const T c3 = get(3);
    const T a = between(c0, c1, p.part[0]);
    const T b = between(c1, c2, p.part[1]);
    const T c = between(c2, c3, p.part[2]);
    Mixed<T> m{};
    m.before = between(a, b, p.part[3]);
    m.after = between(b, c, p.part[4]);
    m.point = between(m.before, m.after, p.part[5]);
    return m;
}

Place bezier_place(unsigned patch, unsigned step, unsigned steps) {
    Place p;
    p.first = 3 * patch;
    std::fill_n(p.part, 6, part_of(step, steps));
    p.along = cut(static_cast<float>(patch) + static_cast<float>(p.part[0]) / 256);
    return p;
}

// `patches`: three less than there are control points. An open end makes the curve reach the last of them.
Place spline_place(unsigned patches, bool open_start, bool open_end, unsigned step, unsigned steps) {
    int patch = static_cast<int>(step / steps);
    int k = part_of(step % steps, steps);
    const int all = static_cast<int>(patches);
    if (patch == all) {
        patch--;
        k = 256;
    }
    const auto knot = [&](int i) {
        if (i < 3 && open_start)
            return 0;
        return i > all + 3 && open_end ? all : i - 3;
    };
    Place p;
    p.first = static_cast<unsigned>(patch);
    p.along = cut(static_cast<float>(patch) + static_cast<float>(k) / 256);
    static constexpr int kKnots[6][2] = {{-2, 1}, {-1, 1}, {0, 1}, {-1, 2}, {0, 2}, {0, 3}};
    for (int n = 0; n < 6; n++) {
        const int i = patch + 3 + kKnots[n][0];
        const int span = knot(i + 4 - kKnots[n][1]) - knot(i);
        const int left = 256 * (patch - knot(i)) + k;
        const int right = 256 * span - left;
        if (span)
            p.part[n] = left <= right ? left / span : 256 - right / span;
    }
    return p;
}

}  // namespace

void Ge::exact_patch(std::uint32_t a, bool spline) {
    const unsigned across = a & 0xFF;
    const unsigned down = a >> 8 & 0xFF;
    const unsigned du = std::max(arg(cmd::divide) & 0x7F, 1u);
    const unsigned dv = std::max(arg(cmd::divide) >> 8 & 0x7F, 1u);
    const unsigned kind = std::min(arg(cmd::ppm) & 3, 2u);  // triangles, lines, points
    Format f = vertex_format();
    const std::vector<Source> control = fetch_all(f, across * down);
    if (!f.position)
        return;
    if (!spline && across >= 2 && down >= 2) {
        // From now on a normal of nothing looks the way the last corner of this did.
        const float* c = control[across * down - 1].position;
        const float* left = control[across * down - 2].position;
        const float* above = control[across * (down - 1) - 1].position;
        float x[2];
        float y[2];
        for (int i = 0; i < 2; i++) {
            x[i] = sum(c[i], -left[i]);
            y[i] = sum(c[i], -above[i]);
        }
        const float z = sum({term(x[0], y[1]), term(-x[1], y[0])});
        zero_normal_ = sign_of(z) * (on(cmd::pface) ? -1 : 1);
    }
    if (across < 4 || down < 4)
        return;

    const bool wants_normal = f.normal || on(cmd::lte) || (arg(cmd::tmap) & 3) == 2;
    const auto point = [&](const Place& u, const Place& v) {
        const auto at = [&](int x, int y) -> const Source& { return control[(v.first + y) * across + u.first + x]; };
        // The four columns, then the row of what they give.
        const auto surface = [&]<class T>(T, const auto& get) {
            Mixed<T> column[4];
            for (int x = 0; x < 4; x++)
                column[x] = along<T>(v, [&](int y) { return get(at(x, y)); });
            struct {
                Mixed<T> row;
                T down;  // how it goes on along the columns
            } out{};
            out.row = along<T>(u, [&](int x) { return column[x].point; });
            if constexpr (std::is_same_v<T, float>) {
                out.down = ge_exact::add(along<T>(u, [&](int x) { return column[x].after; }).point,
                                         -along<T>(u, [&](int x) { return column[x].before; }).point);
            }
            return out;
        };
        Source s;
        float to_right[3];
        float to_below[3];
        for (int i = 0; i < 3; i++) {
            const auto p = surface(0.0f, [&](const Source& c) { return c.position[i]; });
            s.position[i] = p.row.point;
            to_right[i] = ge_exact::add(p.row.after, -p.row.before);
            to_below[i] = p.down;
        }
        for (int i = 0; i < 4; i++) {
            s.color[i] =
                f.color ? static_cast<float>(
                              surface(0, [&](const Source& c) { return whole(c.color[i]) << 7 | 0x7F; }).row.point >> 7)
                        : control[0].color[i];
        }
        for (int i = 0; i < 2; i++) {
            s.uv[i] =
                f.texture ? cut(surface(0.0f, [&](const Source& c) { return c.uv[i]; }).row.point) : (i ? v : u).along;
        }
        s.normal[2] = 1;
        if (wants_normal) {
            for (int i = 0; i < 3; i++) {
                const int j = (i + 1) % 3;
                const int k = (i + 2) % 3;
                s.normal[i] = sum({term(to_right[j], to_below[k]), term(-to_right[k], to_below[j])});
                if (on(cmd::pface))
                    s.normal[i] = -s.normal[i];
            }
        }
        return s;
    };

    std::vector<Source> grid;
    std::vector<std::uint32_t> order;
    const auto piece = [&](const std::vector<Place>& u, const std::vector<Place>& v) {
        const std::size_t from = grid.size();
        const std::size_t wide = u.size();
        if (from + wide * v.size() > kMostVertices)
            throw GeUnknown("a curve of " + std::to_string(from + wide * v.size()) + " vertices");
        for (const Place& y : v) {
            for (const Place& x : u)
                grid.push_back(point(x, y));
        }
        for (std::size_t j = 0; j + 1 < v.size(); j++) {
            for (std::size_t i = 0; i + 1 < wide; i++) {
                const auto left = static_cast<std::uint32_t>(from + j * wide + i);
                const std::uint32_t right = left + 1;
                const std::uint32_t low_left = left + static_cast<std::uint32_t>(wide);
                const std::uint32_t low_right = low_left + 1;
                if (kind == 1) {
                    order.insert(order.end(), {left, low_left, low_left, right});
                    if ((i + 1) % du == 0)
                        order.insert(order.end(), {right, low_right});
                } else {
                    order.insert(order.end(), {left, low_left, right, right, low_left, low_right});
                }
            }
        }
    };
    std::vector<Place> u;
    std::vector<Place> v;
    if (spline) {
        for (unsigned i = 0; i <= (across - 3) * du; i++)
            u.push_back(spline_place(across - 3, a >> 16 & 1, a >> 17 & 1, i, du));
        for (unsigned j = 0; j <= (down - 3) * dv; j++)
            v.push_back(spline_place(down - 3, a >> 18 & 1, a >> 19 & 1, j, dv));
        piece(u, v);
    } else {
        for (unsigned x = 0; x < (across - 1) / 3; x++) {
            u.clear();
            for (unsigned i = 0; i <= du; i++)
                u.push_back(bezier_place(x, i, du));
            for (unsigned y = 0; y < (down - 1) / 3; y++) {
                v.clear();
                for (unsigned j = 0; j <= dv; j++)
                    v.push_back(bezier_place(y, j, dv));
                piece(u, v);
            }
        }
    }
    exact_assemble(f, grid, order, kCurveType[kind], true);
}

}  // namespace vitaemu
