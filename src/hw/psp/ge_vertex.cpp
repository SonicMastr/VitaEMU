// Vertices: reading them, morphing, bones, the matrices, light, clipping, and the putting together
// of primitives and curves.
#include <algorithm>
#include <cmath>
#include <cstring>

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

struct Ge::Lights {
    struct One {
        bool on = false;
        unsigned compute = 0, type = 0;
        float position[3]{}, direction[3]{}, attenuation[3]{}, exponent = 0, cutoff = 0;
        float ambient[3]{}, diffuse[3]{}, specular[3]{};
    };
    One light[4];
    float emissive[3]{}, global[3]{}, ambient[3]{}, diffuse[3]{}, specular[3]{};
    float global_alpha = 0, alpha = 0, shininess = 0;
    unsigned from_vertex = 0;  // which parts of the material the vertex colour takes the place of
    bool enabled = false, separate = false;
};

namespace {

// Eight weights, texture, colour, normal and position of floats, in eight shapes.
constexpr unsigned kMostVertexBytes = 68 * 8;

// `m` is 4 columns of 3.
void apply(const float* m, const float* v, float w, float* out) {
    for (int r = 0; r < 3; r++)
        out[r] = m[r] * v[0] + m[3 + r] * v[1] + m[6 + r] * v[2] + m[9 + r] * w;
}

float dot(const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

void normalize(float* v) {
    const float length = std::sqrt(dot(v, v));
    if (length > 0) {
        for (int i = 0; i < 3; i++)
            v[i] /= length;
    }
}

// A coordinate that is no number is one far outside.
float held(float v, float low, float high) { return v >= low ? std::min(v, high) : low; }

void color_of(std::uint32_t word, float* out) {
    for (int i = 0; i < 3; i++)
        out[i] = static_cast<float>(word >> (8 * i) & 0xFF);
}

Source mix(const Source* sources, const float* factors, unsigned count) {
    Source out;
    for (unsigned n = 0; n < count; n++) {
        const Source& s = sources[n];
        const float k = factors[n];
        for (int i = 0; i < 8; i++)
            out.weight[i] += s.weight[i] * k;
        for (int i = 0; i < 2; i++)
            out.uv[i] += s.uv[i] * k;
        for (int i = 0; i < 4; i++)
            out.color[i] += s.color[i] * k;
        for (int i = 0; i < 3; i++) {
            out.normal[i] += s.normal[i] * k;
            out.position[i] += s.position[i] * k;
        }
    }
    return out;
}

}  // namespace

Ge::Format Ge::vertex_format() const {
    const std::uint32_t t = arg(cmd::vtype);
    Format f;
    f.texture = t & 3;
    f.color = t >> 2 & 7;
    f.normal = t >> 5 & 3;
    f.position = t >> 7 & 3;
    f.weight = t >> 9 & 3;
    f.index = t >> 11 & 3;
    f.weights = f.weight ? (t >> 14 & 7) + 1 : 0;
    f.morphs = (t >> 18 & 7) + 1;
    f.through = t >> 23 & 1;
    if (f.color && f.color < 4)
        throw GeUnknown("a vertex colour of format " + std::to_string(f.color));
    if (!f.position && !exact_)
        throw GeUnknown("a vertex without a position");
    if (f.index == 3)
        throw GeUnknown("indices of format 3");
    if (f.through && f.position == 1 && !exact_)
        throw GeUnknown("an 8-bit position in through mode");
    // Each part is aligned to the size of its elements, and the vertex to the largest of them.
    unsigned at = 0;
    unsigned widest = 1;
    const auto place = [&](unsigned element, unsigned count) {
        at = (at + element - 1) / element * element;
        const unsigned here = at;
        at += element * count;
        widest = std::max(widest, element);
        return here;
    };
    if (f.weight)
        place(size_of(f.weight), f.weights);
    if (f.texture)
        f.at_texture = place(size_of(f.texture), 2);
    if (f.color)
        f.at_color = place(f.color == 7 ? 4 : 2, 1);
    if (f.normal)
        f.at_normal = place(size_of(f.normal), 3);
    if (f.position)
        f.at_position = place(size_of(f.position), 3);
    f.size = (at + widest - 1) / widest * widest;
    return f;
}

Source Ge::fetch(const Format& f, unsigned index) {
    std::uint8_t bytes[kMostVertexBytes];
    read_memory(vadr_ + index * f.size * f.morphs, bytes, std::size_t{f.size} * f.morphs);
    if (exact_)
        return exact_fetch(f, bytes);
    Source parts[8];
    float factor[8];
    for (unsigned m = 0; m < f.morphs; m++) {
        const std::uint8_t* p = bytes + m * f.size;
        Source& s = parts[m];
        factor[m] = f.morphs == 1 ? 1.0f : value(cmd::weight0 + m);
        for (unsigned i = 0; i < f.weights; i++)
            s.weight[i] = component(p + i * size_of(f.weight), f.weight, false, false);
        if (f.texture) {
            for (int i = 0; i < 2; i++)
                s.uv[i] = component(p + f.at_texture + i * size_of(f.texture), f.texture, false, f.through);
        }
        if (f.color) {
            const std::uint8_t* c = p + f.at_color;
            const std::uint32_t v = static_cast<std::uint32_t>(c[0] | c[1] << 8) |
                                    (f.color == 7 ? static_cast<std::uint32_t>(c[2] | c[3] << 8) << 16 : 0);
            std::uint32_t k[4];
            if (f.color == 4) {
                k[0] = (v & 31) * 255 / 31;
                k[1] = (v >> 5 & 63) * 255 / 63;
                k[2] = (v >> 11 & 31) * 255 / 31;
                k[3] = 255;
            } else if (f.color == 5) {
                k[0] = (v & 31) * 255 / 31;
                k[1] = (v >> 5 & 31) * 255 / 31;
                k[2] = (v >> 10 & 31) * 255 / 31;
                k[3] = (v >> 15) * 255;
            } else if (f.color == 6) {
                k[0] = (v & 15) * 17;
                k[1] = (v >> 4 & 15) * 17;
                k[2] = (v >> 8 & 15) * 17;
                k[3] = (v >> 12 & 15) * 17;
            } else {
                k[0] = v & 0xFF;
                k[1] = v >> 8 & 0xFF;
                k[2] = v >> 16 & 0xFF;
                k[3] = v >> 24;
            }
            for (int i = 0; i < 4; i++)
                s.color[i] = static_cast<float>(k[i]);
        }
        if (f.normal) {
            for (int i = 0; i < 3; i++)
                s.normal[i] = component(p + f.at_normal + i * size_of(f.normal), f.normal, true, false);
        }
        for (int i = 0; i < 3; i++) {
            // In through mode x and y are pixels and z is an unsigned depth.
            s.position[i] =
                component(p + f.at_position + i * size_of(f.position), f.position, !(f.through && i == 2), f.through);
        }
    }
    Source out = f.morphs == 1 ? parts[0] : mix(parts, factor, f.morphs);
    if (!f.color) {
        color_of(arg(cmd::mac), out.color);
        out.color[3] = static_cast<float>(arg(cmd::maa) & 0xFF);
    }
    return out;
}

std::vector<Source> Ge::fetch_all(const Format& f, unsigned count) {
    std::vector<Source> out;
    out.reserve(count);
    if (!f.index) {
        for (unsigned n = 0; n < count; n++)
            out.push_back(fetch(f, n));
        vadr_ += count * f.size * f.morphs;
    } else {
        const unsigned size = f.index;  // 1 or 2 bytes
        for (unsigned n = 0; n < count; n++) {
            std::uint8_t b[2] = {};
            read_memory(iadr_ + n * size, b, size);
            out.push_back(fetch(f, static_cast<unsigned>(b[0] | b[1] << 8)));
        }
        iadr_ += count * size;
    }
    vertices_ += count;
    return out;
}

std::unique_ptr<Ge::Lights> Ge::lights() const {
    auto l = std::make_unique<Lights>();
    l->enabled = on(cmd::lte);
    l->separate = on(cmd::lmode);
    l->from_vertex = arg(cmd::material) & 7;
    color_of(arg(cmd::mec), l->emissive);
    color_of(arg(cmd::ac), l->global);
    color_of(arg(cmd::mac), l->ambient);
    color_of(arg(cmd::mdc), l->diffuse);
    color_of(arg(cmd::msc), l->specular);
    l->global_alpha = static_cast<float>(arg(cmd::aa) & 0xFF);
    l->alpha = static_cast<float>(arg(cmd::maa) & 0xFF);
    l->shininess = value(cmd::mk);
    for (unsigned n = 0; n < 4; n++) {
        Lights::One& one = l->light[n];
        one.on = on(cmd::le0 + n);
        if (!one.on || !l->enabled)
            continue;
        one.compute = arg(cmd::ltype0 + n) & 3;
        one.type = arg(cmd::ltype0 + n) >> 8 & 3;
        if (one.compute == 3 || one.type == 3)
            throw GeUnknown("a light of type " + std::to_string(arg(cmd::ltype0 + n)));
        for (unsigned i = 0; i < 3; i++) {
            one.position[i] = value(cmd::lx0 + 3 * n + i);
            one.direction[i] = value(cmd::ldx0 + 3 * n + i);
            one.attenuation[i] = value(cmd::lka0 + 3 * n + i);
        }
        one.exponent = value(cmd::lks0 + n);
        one.cutoff = value(cmd::lko0 + n);
        color_of(arg(cmd::lac0 + 3 * n), one.ambient);
        color_of(arg(cmd::lac0 + 3 * n + 1), one.diffuse);
        color_of(arg(cmd::lac0 + 3 * n + 2), one.specular);
    }
    return l;
}

// The colours of a vertex from its place and normal in the world.
void Ge::light(const Lights& l, const float* position, const float* normal, const float* vertex, Clip& out) {
    const float* ambient = l.from_vertex & 1 ? vertex : l.ambient;
    const float* diffuse = l.from_vertex & 2 ? vertex : l.diffuse;
    const float* specular = l.from_vertex & 4 ? vertex : l.specular;
    float sum[3];
    float shine[3] = {};
    for (int i = 0; i < 3; i++)
        sum[i] = l.emissive[i] + l.global[i] * ambient[i] / 255;
    for (const Lights::One& one : l.light) {
        if (!one.on)
            continue;
        float toward[3] = {one.position[0], one.position[1], one.position[2]};
        float strength = 1;
        if (one.type) {  // a point or a spot: from where the vertex is
            for (int i = 0; i < 3; i++)
                toward[i] -= position[i];
            const float d = std::sqrt(dot(toward, toward));
            const float fall = one.attenuation[0] + one.attenuation[1] * d + one.attenuation[2] * d * d;
            strength = fall > 0 ? std::clamp(1 / fall, 0.0f, 1.0f) : 1.0f;
        }
        normalize(toward);
        if (one.type == 2) {
            float axis[3] = {one.direction[0], one.direction[1], one.direction[2]};
            normalize(axis);
            const float along = dot(axis, toward);
            strength *= along >= one.cutoff ? std::pow(std::max(along, 0.0f), one.exponent) : 0.0f;
        }
        const float facing = dot(normal, toward);
        float lit = std::max(facing, 0.0f);
        if (one.compute == 2)
            lit = std::pow(lit, l.shininess);
        for (int i = 0; i < 3; i++)
            sum[i] += strength * (one.ambient[i] * ambient[i] + one.diffuse[i] * diffuse[i] * lit) / 255;
        if (one.compute == 1 && facing >= 0) {
            float half[3] = {toward[0], toward[1], toward[2] + 1};  // the eye looks along z
            normalize(half);
            const float gleam = std::pow(std::max(dot(normal, half), 0.0f), l.shininess);
            for (int i = 0; i < 3; i++)
                shine[i] += strength * one.specular[i] * specular[i] * gleam / 255;
        }
    }
    for (int i = 0; i < 3; i++) {
        out.f[Clip::r + i] = std::clamp(sum[i] + (l.separate ? 0 : shine[i]), 0.0f, 255.0f);
        out.f[Clip::sr + i] = l.separate ? std::clamp(shine[i], 0.0f, 255.0f) : 0;
    }
    out.f[Clip::a] = l.global_alpha * (l.from_vertex & 1 ? vertex[3] : l.alpha) / 255;
}

Clip Ge::transform(const Format& f, const Source& s, const Lights* lights) {
    float position[3] = {s.position[0], s.position[1], s.position[2]};
    float normal[3] = {s.normal[0], s.normal[1], f.normal ? s.normal[2] : 1.0f};
    if (!f.normal)
        normal[0] = normal[1] = 0;
    if (on(cmd::nrev)) {
        for (float& n : normal)
            n = -n;
    }
    if (f.weights) {
        float p[3] = {};
        float n[3] = {};
        for (unsigned j = 0; j < f.weights; j++) {
            float bp[3];
            float bn[3];
            apply(&bone_[12 * j], position, 1, bp);
            apply(&bone_[12 * j], normal, 0, bn);
            for (int i = 0; i < 3; i++) {
                p[i] += s.weight[j] * bp[i];
                n[i] += s.weight[j] * bn[i];
            }
        }
        std::copy_n(p, 3, position);
        std::copy_n(n, 3, normal);
    }
    float world[3];
    float world_normal[3];
    float view[3];
    apply(world_.data(), position, 1, world);
    apply(world_.data(), normal, 0, world_normal);
    normalize(world_normal);
    apply(view_.data(), world, 1, view);
    Clip out;
    for (int r = 0; r < 4; r++)
        out.f[Clip::x + r] = proj_[r] * view[0] + proj_[4 + r] * view[1] + proj_[8 + r] * view[2] + proj_[12 + r];

    for (int i = 0; i < 4; i++)
        out.f[Clip::r + i] = std::clamp(s.color[i], 0.0f, 255.0f);
    if (lights && lights->enabled)
        light(*lights, world, world_normal, s.color, out);

    float u = s.uv[0];
    float v = s.uv[1];
    float q = 1;
    switch (arg(cmd::tmap) & 3) {
    case 0:
        u = u * value(cmd::su) + value(cmd::tu);
        v = v * value(cmd::sv) + value(cmd::tv);
        break;
    case 1: {  // a matrix over a chosen part of the vertex
        float in[3] = {position[0], position[1], position[2]};
        const unsigned from = arg(cmd::tmap) >> 8 & 3;
        if (from == 1) {
            in[0] = s.uv[0];
            in[1] = s.uv[1];
            in[2] = 0;
        } else if (from >= 2) {
            std::copy_n(normal, 3, in);
            if (from == 2)
                normalize(in);
        }
        float to[3];
        apply(tgen_.data(), in, 1, to);
        u = to[0];
        v = to[1];
        q = to[2];
        break;
    }
    case 2: {  // what two lights see of the normal: an environment map
        for (int i = 0; i < 2; i++) {
            const unsigned n = arg(cmd::tshade) >> (8 * i) & 3;
            float toward[3] = {value(cmd::lx0 + 3 * n), value(cmd::lx0 + 3 * n + 1), value(cmd::lx0 + 3 * n + 2)};
            normalize(toward);
            (i ? v : u) = (1 + dot(toward, world_normal)) / 2;
        }
        break;
    }
    default: throw GeUnknown("texture mapping 3");
    }
    out.f[Clip::u] = u;
    out.f[Clip::v] = v;
    out.f[Clip::q] = q;
    out.f[Clip::fog] = std::clamp((value(cmd::fog1) + view[2]) * value(cmd::fog2), 0.0f, 1.0f);
    return out;
}

// Into the drawing area. x and y are first those of the engine's own space of 4096, then of the
// frame buffer.
Screen Ge::project(const Clip& c) const {
    Screen out;
    const float iw = 1 / c.f[Clip::w];
    const float x = value(cmd::sx) * c.f[Clip::x] * iw + value(cmd::tx);
    const float y = value(cmd::sy) * c.f[Clip::y] * iw + value(cmd::ty);
    out.x = static_cast<std::int32_t>(std::floor(held(x, -1e6f, 1e6f) * 16)) -
            static_cast<std::int32_t>(arg(cmd::offsetx) & 0xFFFF);
    out.y = static_cast<std::int32_t>(std::floor(held(y, -1e6f, 1e6f) * 16)) -
            static_cast<std::int32_t>(arg(cmd::offsety) & 0xFFFF);
    out.z = value(cmd::sz) * c.f[Clip::z] * iw + value(cmd::tz);
    out.iw = iw;
    out.r = c.f[Clip::r];
    out.g = c.f[Clip::g];
    out.b = c.f[Clip::b];
    out.a = c.f[Clip::a];
    out.sr = c.f[Clip::sr];
    out.sg = c.f[Clip::sg];
    out.sb = c.f[Clip::sb];
    // In clip space a whole texture is 1; the pixels count in texels.
    const std::uint32_t size = arg(cmd::tsize0);
    out.u = c.f[Clip::u] * static_cast<float>(1u << (size & 15));
    out.v = c.f[Clip::v] * static_cast<float>(1u << (size >> 8 & 15));
    out.q = c.f[Clip::q];
    out.fog = c.f[Clip::fog];
    return out;
}

Screen Ge::through(const Format& /*unused*/, const Source& s) {
    Screen out;
    out.x = static_cast<std::int32_t>(std::floor(held(s.position[0], -4096, 4096) * 16));
    out.y = static_cast<std::int32_t>(std::floor(held(s.position[1], -4096, 4096) * 16));
    out.z = held(s.position[2], 0, 65535);
    out.r = s.color[0];
    out.g = s.color[1];
    out.b = s.color[2];
    out.a = s.color[3];
    out.u = s.uv[0];
    out.v = s.uv[1];
    return out;
}

namespace {

// How far inside a plane a vertex is: in front of the eye, then in front of the near plane.
float inside(const Clip& c, int plane) { return plane == 0 ? c.f[Clip::w] - 1e-5f : c.f[Clip::z] + c.f[Clip::w]; }

Clip between(const Clip& a, const Clip& b, float t) {
    Clip out;
    for (int i = 0; i < Clip::count; i++)
        out.f[i] = a.f[i] + (b.f[i] - a.f[i]) * t;
    return out;
}

// The part of a polygon on the inner side of a plane.
std::vector<Clip> cut(const std::vector<Clip>& in, int plane) {
    std::vector<Clip> out;
    for (std::size_t n = 0; n < in.size(); n++) {
        const Clip& a = in[n];
        const Clip& b = in[(n + 1) % in.size()];
        const float da = inside(a, plane);
        const float db = inside(b, plane);
        if (da >= 0)
            out.push_back(a);
        if ((da >= 0) != (db >= 0))
            out.push_back(between(a, b, da / (da - db)));
    }
    return out;
}

// A primitive with a vertex outside the engine's space is not drawn at all.
bool in_space(const Screen& s, std::uint32_t offset_x, std::uint32_t offset_y) {
    const std::int64_t x = std::int64_t{s.x} + offset_x;
    const std::int64_t y = std::int64_t{s.y} + offset_y;
    return x >= 0 && x < 4096 * 16 && y >= 0 && y < 4096 * 16;
}

}  // namespace

void Ge::triangle(Screen a, Screen b, Screen c, unsigned cull) {
    const std::int64_t area = std::int64_t{b.x - a.x} * (c.y - a.y) - std::int64_t{c.x - a.x} * (b.y - a.y);
    if (!area || (cull == 1 && area < 0) || (cull == 2 && area > 0))
        return;
    Primitive p;
    p.kind = Primitive::Kind::triangle;
    p.state = static_cast<std::uint32_t>(states_.size() - 1);
    p.v[0] = a;
    p.v[1] = area > 0 ? b : c;
    p.v[2] = area > 0 ? c : b;
    add(p);
}

void Ge::triangle(const Format& /*unused*/, Clip a, Clip b, Clip c, unsigned cull) {
    const bool clip = on(cmd::cle);
    std::vector<Clip> polygon = {a, b, c};
    if (clip) {
        polygon = cut(cut(polygon, 0), 1);
    } else {
        for (const Clip& v : polygon) {
            if (!(v.f[Clip::w] > 0))
                return;
        }
    }
    if (polygon.size() < 3)
        return;
    std::vector<Screen> screen;
    for (const Clip& v : polygon) {
        Screen s = project(v);
        if (!in_space(s, arg(cmd::offsetx) & 0xFFFF, arg(cmd::offsety) & 0xFFFF))
            return;
        if (!clip && !(s.z >= 0 && s.z <= 65535))
            return;
        s.z = held(s.z, 0, 65535);
        screen.push_back(s);
    }
    for (std::size_t n = 1; n + 1 < screen.size(); n++)
        triangle(screen[0], screen[n], screen[n + 1], cull);
}

void Ge::assemble(const Format& f, const std::vector<Source>& source, const std::vector<std::uint32_t>& order,
                  unsigned type, bool patched) {
    if (exact_) {
        exact_assemble(f, source, order, type, patched);
        return;
    }
    if (order.empty())
        return;
    make_state(f.through);
    const bool flat = !on(cmd::shade);
    // Which way round a triangle must be to be seen: none in through mode or when clearing.
    const bool culled = (patched ? on(cmd::pce) : on(cmd::bce)) && !f.through && !on(cmd::cmode);
    unsigned cull = 0;
    if (culled)
        cull = arg(cmd::cull) & 1 ? 1 : 2;  // 1: those that go clockwise on the screen are seen
    if (cull && patched && on(cmd::pface))
        cull = 3 - cull;

    std::vector<Screen> flat_screen;
    std::vector<Clip> clip;
    if (f.through) {
        for (const Source& s : source)
            flat_screen.push_back(through(f, s));
    } else {
        const std::unique_ptr<Lights> l = lights();
        for (const Source& s : source)
            clip.push_back(transform(f, s, l.get()));
    }
    const auto number = static_cast<std::uint32_t>(states_.size() - 1);
    const std::uint32_t offset_x = arg(cmd::offsetx) & 0xFFFF;
    const std::uint32_t offset_y = arg(cmd::offsety) & 0xFFFF;

    // A vertex that must be drawn whole: false if it is behind the eye or outside the space.
    const auto whole = [&](std::uint32_t n, Screen& out) {
        if (f.through) {
            out = flat_screen[n];
            return true;
        }
        if (!(clip[n].f[Clip::w] > 0))
            return false;
        out = project(clip[n]);
        const bool deep = out.z >= 0 && out.z <= 65535;
        out.z = held(out.z, 0, 65535);
        return in_space(out, offset_x, offset_y) && (deep || on(cmd::cle));
    };

    const auto draw = [&](std::uint32_t i, std::uint32_t j, std::uint32_t k) {
        // Flat shading takes the colour of the last vertex.
        if (f.through) {
            Screen a = flat_screen[i];
            Screen b = flat_screen[j];
            Screen c = flat_screen[k];
            if (flat) {
                for (Screen* v : {&a, &b}) {
                    v->r = c.r;
                    v->g = c.g;
                    v->b = c.b;
                    v->a = c.a;
                }
            }
            triangle(a, b, c, cull);
        } else {
            Clip a = clip[i];
            Clip b = clip[j];
            Clip c = clip[k];
            if (flat) {
                for (Clip* v : {&a, &b})
                    std::copy_n(&c.f[Clip::r], Clip::u - Clip::r, &v->f[Clip::r]);
            }
            triangle(f, a, b, c, cull);
        }
    };

    const std::size_t count = order.size();
    switch (type) {
    case 0:  // points
        for (std::size_t n = 0; n < count; n++) {
            Primitive p;
            p.kind = Primitive::Kind::point;
            p.state = number;
            if (whole(order[n], p.v[0]))
                add(p);
        }
        break;
    case 1:  // lines
    case 2:  // a strip of lines
        for (std::size_t n = 0; n + 1 < count; n += type == 1 ? 2 : 1) {
            Primitive p;
            p.kind = Primitive::Kind::line;
            p.state = number;
            bool ok;
            if (!f.through && on(cmd::cle)) {
                Clip a = clip[order[n]];
                Clip b = clip[order[n + 1]];
                ok = true;
                for (int plane = 0; plane < 2 && ok; plane++) {
                    const float da = inside(a, plane);
                    const float db = inside(b, plane);
                    if (da < 0 && db < 0) {
                        ok = false;
                    } else if (da < 0) {
                        a = between(a, b, da / (da - db));
                    } else if (db < 0) {
                        b = between(a, b, da / (da - db));
                    }
                }
                if (ok) {
                    p.v[0] = project(a);
                    p.v[1] = project(b);
                    ok = in_space(p.v[0], offset_x, offset_y) && in_space(p.v[1], offset_x, offset_y);
                    for (int i = 0; i < 2; i++)
                        p.v[i].z = held(p.v[i].z, 0, 65535);
                }
            } else {
                ok = whole(order[n], p.v[0]) && whole(order[n + 1], p.v[1]);
            }
            if (!ok)
                continue;
            if (flat) {
                p.v[0].r = p.v[1].r;
                p.v[0].g = p.v[1].g;
                p.v[0].b = p.v[1].b;
                p.v[0].a = p.v[1].a;
            }
            add(p);
        }
        break;
    case 3:
        for (std::size_t n = 0; n + 2 < count; n += 3)
            draw(order[n], order[n + 1], order[n + 2]);
        break;
    case 4:  // a strip: every other triangle is the other way round
        for (std::size_t n = 0; n + 2 < count; n++)
            draw(order[n + (n & 1)], order[n + 1 - (n & 1)], order[n + 2]);
        break;
    case 5:  // a fan
        for (std::size_t n = 1; n + 1 < count; n++)
            draw(order[0], order[n], order[n + 1]);
        break;
    case 6:  // sprites: a rectangle from two corners
        for (std::size_t n = 0; n + 1 < count; n += 2) {
            Primitive p;
            p.kind = Primitive::Kind::sprite;
            p.state = number;
            if (!whole(order[n], p.v[0]) || !whole(order[n + 1], p.v[1]))
                continue;
            if (!f.through) {
                // Across a sprite the texture goes straight: divide at the corners.
                for (int i = 0; i < 2; i++) {
                    p.v[i].u /= p.v[i].q;
                    p.v[i].v /= p.v[i].q;
                    p.v[i].q = 1;
                    p.v[i].iw = 1;
                }
            }
            add(p);
        }
        break;
    default: throw GeUnknown("primitive type " + std::to_string(type));
    }
}

void Ge::primitive(std::uint32_t a) {
    const unsigned count = a & 0xFFFF;
    const unsigned type = a >> 16 & 7;
    if (type == 7)
        throw GeUnknown("primitive type 7, which goes on with the one before");
    if (!count)
        return;
    const Format f = vertex_format();
    const std::vector<Source> source = fetch_all(f, count);
    std::vector<std::uint32_t> order(count);
    for (unsigned n = 0; n < count; n++)
        order[n] = n;
    assemble(f, source, order, type, false);
}

// The box round an object: is any of it where it could be seen? BJUMP goes by the answer.
void Ge::bounding_box(std::uint32_t a) {
    const unsigned count = a & 0xFFFF;
    visible_ = false;
    if (!count)
        return;
    const Format f = vertex_format();
    const std::vector<Source> source = fetch_all(f, count);
    const auto left = static_cast<float>(arg(cmd::scissor1) & 0x3FF);
    const auto top = static_cast<float>(arg(cmd::scissor1) >> 10 & 0x3FF);
    const auto right = static_cast<float>((arg(cmd::scissor2) & 0x3FF) + 1);
    const auto bottom = static_cast<float>((arg(cmd::scissor2) >> 10 & 0x3FF) + 1);
    unsigned all = 0x3F;
    for (const Source& s : source) {
        unsigned out = 0;
        if (f.through) {
            out = (s.position[0] < left ? 1u : 0u) | (s.position[0] > right ? 2u : 0u) |
                  (s.position[1] < top ? 4u : 0u) | (s.position[1] > bottom ? 8u : 0u);
        } else {
            const Clip c = exact_ ? exact_place(f, s) : transform(f, s, nullptr);
            const float w = c.f[Clip::w];
            // The sides of the scissor, taken back through the viewport without dividing.
            const float x = value(cmd::sx) * c.f[Clip::x] +
                            (value(cmd::tx) - static_cast<float>(arg(cmd::offsetx) & 0xFFFF) / 16) * w;
            const float y = value(cmd::sy) * c.f[Clip::y] +
                            (value(cmd::ty) - static_cast<float>(arg(cmd::offsety) & 0xFFFF) / 16) * w;
            out = (x < left * w ? 1u : 0u) | (x > right * w ? 2u : 0u) | (y < top * w ? 4u : 0u) |
                  (y > bottom * w ? 8u : 0u) | (c.f[Clip::z] < -w ? 16u : 0u) | (c.f[Clip::z] > w ? 32u : 0u);
        }
        all &= out;
    }
    visible_ = !all;
}

namespace {

// The cubic basis over one stretch of a B-spline: which control points count, and how much.
struct Basis {
    int first;
    float factor[4];
};

// `count` control points; clamped ends make the curve reach the first or last of them.
std::vector<Basis> spline_basis(unsigned count, unsigned divisions, bool clamp_start, bool clamp_end) {
    const int n = static_cast<int>(count);
    const int spans = n - 3;
    std::vector<float> knot(static_cast<std::size_t>(n) + 4);
    for (int i = 0; i < n + 4; i++)
        knot[i] = static_cast<float>(i - 3);
    for (int i = 0; i < 3; i++) {
        if (clamp_start)
            knot[i] = 0;
        if (clamp_end)
            knot[n + 1 + i] = static_cast<float>(spans);
    }
    std::vector<Basis> out;
    for (int step = 0; step <= spans * static_cast<int>(divisions); step++) {
        const float t = static_cast<float>(step) / static_cast<float>(divisions);
        const int span = std::min(step / static_cast<int>(divisions), spans - 1) + 3;
        float value[4] = {1, 0, 0, 0};
        float left[4];
        float right[4];
        for (int degree = 1; degree <= 3; degree++) {
            left[degree] = t - knot[span + 1 - degree];
            right[degree] = knot[span + degree] - t;
            float saved = 0;
            for (int r = 0; r < degree; r++) {
                const float part = value[r] / (right[r + 1] + left[degree - r]);
                value[r] = saved + right[r + 1] * part;
                saved = left[degree - r] * part;
            }
            value[degree] = saved;
        }
        out.push_back({span - 3, {value[0], value[1], value[2], value[3]}});
    }
    return out;
}

// Bezier patches of 4 by 4 that share their edges.
std::vector<Basis> bezier_basis(unsigned count, unsigned divisions) {
    const unsigned patches = (count - 1) / 3;
    std::vector<Basis> out;
    for (unsigned step = 0; step <= patches * divisions; step++) {
        const unsigned patch = std::min(step / divisions, patches - 1);
        const float t = static_cast<float>(step - patch * divisions) / static_cast<float>(divisions);
        const float s = 1 - t;
        out.push_back({static_cast<int>(3 * patch), {s * s * s, 3 * s * s * t, 3 * s * t * t, t * t * t}});
    }
    return out;
}

}  // namespace

// A curved surface: a grid of control points is cut into a finer grid, which is drawn like any
// other vertices.
void Ge::patch(std::uint32_t a, bool spline) {
    if (exact_) {
        exact_patch(a, spline);
        return;
    }
    const unsigned across = a & 0xFF;
    const unsigned down = a >> 8 & 0xFF;
    const unsigned du = arg(cmd::divide) & 0xFF;
    const unsigned dv = arg(cmd::divide) >> 8 & 0xFF;
    if (!du || !dv || du > 64 || dv > 64)
        throw GeUnknown("a curve cut into " + std::to_string(du) + " by " + std::to_string(dv));
    const unsigned kind = arg(cmd::ppm) & 3;
    if (kind == 3)
        throw GeUnknown("patch primitive 3");
    Format f = vertex_format();
    const std::vector<Source> control = fetch_all(f, across * down);
    if (across < 4 || down < 4)
        return;
    const std::vector<Basis> u = spline ? spline_basis(across, du, a >> 16 & 1, a >> 17 & 1) : bezier_basis(across, du);
    const std::vector<Basis> v = spline ? spline_basis(down, dv, a >> 18 & 1, a >> 19 & 1) : bezier_basis(down, dv);
    const std::size_t width = u.size();
    const std::size_t height = v.size();
    if (width * height > kMostVertices)
        throw GeUnknown("a curve of " + std::to_string(width * height) + " vertices");

    std::vector<Source> grid(width * height);
    for (std::size_t j = 0; j < height; j++) {
        for (std::size_t i = 0; i < width; i++) {
            Source points[16];
            float factor[16];
            for (int y = 0; y < 4; y++) {
                for (int x = 0; x < 4; x++) {
                    points[4 * y + x] = control[static_cast<std::size_t>(v[j].first + y) * across + u[i].first + x];
                    factor[4 * y + x] = u[i].factor[x] * v[j].factor[y];
                }
            }
            Source& out = grid[j * width + i] = mix(points, factor, 16);
            if (!f.texture) {  // the place on the surface, in patches
                out.uv[0] = static_cast<float>(i) / static_cast<float>(du);
                out.uv[1] = static_cast<float>(j) / static_cast<float>(dv);
            }
        }
    }
    if (!f.normal) {
        // The normal is across the two directions of the surface.
        for (std::size_t j = 0; j < height; j++) {
            for (std::size_t i = 0; i < width; i++) {
                const Source& left = grid[j * width + (i ? i - 1 : 0)];
                const Source& right = grid[j * width + std::min(i + 1, width - 1)];
                const Source& above = grid[(j ? j - 1 : 0) * width + i];
                const Source& below = grid[std::min(j + 1, height - 1) * width + i];
                float s[3];
                float t[3];
                for (int k = 0; k < 3; k++) {
                    s[k] = right.position[k] - left.position[k];
                    t[k] = below.position[k] - above.position[k];
                }
                float* n = grid[j * width + i].normal;
                n[0] = s[1] * t[2] - s[2] * t[1];
                n[1] = s[2] * t[0] - s[0] * t[2];
                n[2] = s[0] * t[1] - s[1] * t[0];
                normalize(n);
                if (on(cmd::pface)) {
                    for (int k = 0; k < 3; k++)
                        n[k] = -n[k];
                }
            }
        }
        f.normal = 3;
    }

    std::vector<std::uint32_t> order;
    const auto at = [&](std::size_t i, std::size_t j) { return static_cast<std::uint32_t>(j * width + i); };
    for (std::size_t j = 0; j < height; j++) {
        for (std::size_t i = 0; i < width; i++) {
            const bool right = i + 1 < width;
            const bool below = j + 1 < height;
            if (kind == 2) {
                order.push_back(at(i, j));
            } else if (kind == 1) {
                if (right)
                    order.insert(order.end(), {at(i, j), at(i + 1, j)});
                if (below)
                    order.insert(order.end(), {at(i, j), at(i, j + 1)});
            } else if (right && below) {
                order.insert(order.end(),
                             {at(i, j), at(i + 1, j), at(i, j + 1), at(i + 1, j), at(i + 1, j + 1), at(i, j + 1)});
            }
        }
    }
    assemble(f, grid, order, kCurveType[kind], true);
}

}  // namespace vitaemu
