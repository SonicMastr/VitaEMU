// Our programs for the PSP bench, built by the test's assembler and put into plain ELF files:
// colour bars by the core, a turning textured cube by the graphics engine's list (with the
// matrices from the FPU, or the vertices from the vector unit), and a call of the ARM over the
// lines. They use the hardware only; there is no kernel under them.
#pragma once

#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <initializer_list>
#include <numbers>
#include <string>
#include <utility>
#include <vector>

#include "allegrex_asm.h"
#include "hw/psp/ge.h"
#include "hw/psp/psp_bus.h"
#include "hw/psp/psp_system.h"

namespace vitaemu::pspprograms {

using namespace allegrexasm;
namespace gc = vitaemu::ge::cmd;

constexpr std::uint32_t kLoad = 0x88804000;  // cached kernel space; physical 0x08804000
constexpr std::uint32_t kPhys = 0x1FFFFFFF, kUncached = 0xA0000000;
constexpr std::uint32_t kEdram = pspmap::edram;
// In the video RAM: two pictures of 512 x 272 in 8888, and depth behind them.
constexpr std::uint32_t kPicture0 = 0, kPicture1 = 0x88000, kDepth = 0x110000;

// A plain ELF32 executable of one segment.
inline Bytes elf_file(const Bytes& segment, std::uint32_t address, std::uint32_t entry, std::uint32_t memory_size = 0) {
    Bytes out(52 + 32, 0);
    const auto put16 = [&](std::size_t at, std::uint32_t v) {
        out[at] = v & 0xFF;
        out[at + 1] = v >> 8 & 0xFF;
    };
    const auto put32 = [&](std::size_t at, std::uint32_t v) {
        put16(at, v & 0xFFFF);
        put16(at + 2, v >> 16);
    };
    out[0] = 0x7F;
    out[1] = 'E';
    out[2] = 'L';
    out[3] = 'F';
    out[4] = 1;
    out[5] = 1;
    out[6] = 1;
    put16(16, 2);
    put16(18, 8);
    put32(20, 1);
    put32(24, entry);
    put32(28, 52);
    put16(40, 52);
    put16(42, 32);
    put16(44, 1);
    put32(52, 1);
    put32(56, 84);
    put32(60, address);
    put32(64, address);
    put32(68, static_cast<std::uint32_t>(segment.size()));
    put32(72, memory_size ? memory_size : static_cast<std::uint32_t>(segment.size()));
    put32(76, 7);
    put32(80, 16);
    out.insert(out.end(), segment.begin(), segment.end());
    return out;
}

inline Bytes program_of(const Asm& a) { return elf_file(a.bytes(), kLoad, a.address_of("start")); }

// ---------------------------------------------------------------- pieces

// Stores a word at a physical address, uncached.
inline void set(Asm& a, std::uint32_t at, std::uint32_t value) {
    a.li(t0, kUncached | at);
    a.li(t1, value);
    a.sw(t1, 0, t0);
}

// The LCD controller with the driver's timing (525 x 286 at 9 MHz), and DMACplus channel 0
// feeding it 480 x 272 of 8888 from `picture` in the video RAM, 512 across.
inline void display_on(Asm& a, std::uint32_t picture) {
    set(a, pspmap::dmacplus + 0x100, kEdram + picture);
    set(a, pspmap::dmacplus + 0x104, 0);  // 8-8-8-8
    set(a, pspmap::dmacplus + 0x108, 480);
    set(a, pspmap::dmacplus + 0x10C, 512);
    set(a, pspmap::dmacplus + 0x110, 3);
    const std::uint32_t timing[8] = {123, 6, 6, 1440, 2, 2, 10, 272};
    for (unsigned i = 0; i < 8; i++)
        set(a, pspmap::lcdc + 0x10 + 4 * i, timing[i]);
    set(a, pspmap::lcdc + 0x70, 1);
    set(a, pspmap::lcdc, 3);
}

// Fills the picture's 480 x 272 (or a column of it) with one colour, by the core.
inline void fill(Asm& a, const std::string& name, std::uint32_t at, unsigned width, int colour_register) {
    a.li(t0, kUncached | (kEdram + at));
    a.li(t3, 272);
    a.label(name + "_row");
    a.li(t4, width);
    a.label(name + "_pixel");
    a.sw(colour_register, 0, t0);
    a.addiu(t4, t4, -1);
    a.bne(t4, zero, name + "_pixel");
    a.addiu(t0, t0, 4);
    a.addiu(t3, t3, -1);
    a.bne(t3, zero, name + "_row");
    a.addiu(t0, t0, static_cast<int>((512 - width) * 4));
}

// ---------------------------------------------------------------- (a) colour bars

constexpr std::uint32_t kBars[8] = {0xFFFFFFFF, 0xFF00FFFF, 0xFFFFFF00, 0xFF00FF00,
                                    0xFFFF00FF, 0xFF0000FF, 0xFFFF0000, 0xFF000000};

inline Bytes colour_bars() {
    Asm a(kLoad);
    a.label("start");
    for (unsigned n = 0; n < 8; n++) {
        a.li(t2, kBars[n]);
        fill(a, "bar" + std::to_string(n), kPicture0 + n * 60 * 4, 60, t2);
    }
    display_on(a, kPicture0);
    a.label("done");
    a.halt();
    a.b("done");
    a.nop();
    return program_of(a);
}

// ---------------------------------------------------------------- (b), (c) the cube

constexpr float kPi = std::numbers::pi_v<float>;
constexpr float kYaw = 30, kPitch = 25, kYawStep = 2, kPitchStep = 1.2f;  // degrees; a step a frame
constexpr float kDistance = 4.5f;
constexpr unsigned kCubeVertices = 36, kVertexWords = 6;  // u v colour x y z

inline std::uint32_t bits(float f) { return std::bit_cast<std::uint32_t>(f); }

// 64 x 64: a checkerboard, a dark frame, and an F, which shows if a face is mirrored.
inline std::vector<std::uint32_t> cube_texture() {
    std::vector<std::uint32_t> t(64 * 64);
    for (int y = 0; y < 64; y++) {
        for (int x = 0; x < 64; x++) {
            std::uint32_t c = (x / 8 + y / 8) & 1 ? 0xFFA8A8A8 : 0xFFFFFFFF;
            const bool frame = x < 3 || y < 3 || x >= 61 || y >= 61;
            const bool letter = (x >= 20 && x < 27 && y >= 14 && y < 50) || (x >= 27 && x < 45 && y >= 14 && y < 21) ||
                                (x >= 27 && x < 39 && y >= 29 && y < 35);
            if (frame || letter)
                c = 0xFF101010;
            t[y * 64 + x] = c;
        }
    }
    return t;
}

// Six faces of two triangles, a colour each. A face's corners run as the texture's do when it is
// looked at from outside.
inline std::vector<std::uint32_t> cube_vertices() {
    struct Face {
        float n[3], right[3], up[3];
        std::uint32_t colour;
    };
    const Face faces[6] = {
        {{0, 0, 1}, {1, 0, 0}, {0, 1, 0}, 0xFF5050FF},    // front, red
        {{0, 0, -1}, {-1, 0, 0}, {0, 1, 0}, 0xFFFFFF40},  // back, cyan
        {{1, 0, 0}, {0, 0, -1}, {0, 1, 0}, 0xFF40E040},   // right, green
        {{-1, 0, 0}, {0, 0, 1}, {0, 1, 0}, 0xFFFF50FF},   // left, magenta
        {{0, 1, 0}, {1, 0, 0}, {0, 0, -1}, 0xFFFF9050},   // top, blue
        {{0, -1, 0}, {1, 0, 0}, {0, 0, 1}, 0xFF40FFFF},   // bottom, yellow
    };
    std::vector<std::uint32_t> out;
    for (const Face& f : faces) {
        const int corners[6][2] = {{0, 0}, {0, 1}, {1, 1}, {0, 0}, {1, 1}, {1, 0}};
        for (const auto& c : corners) {
            out.push_back(bits(static_cast<float>(c[0])));
            out.push_back(bits(static_cast<float>(c[1])));
            out.push_back(f.colour);
            for (int i = 0; i < 3; i++)
                out.push_back(bits(f.n[i] + f.right[i] * (c[0] ? 1.0f : -1.0f) + f.up[i] * (c[1] ? -1.0f : 1.0f)));
        }
    }
    return out;
}

// The list of a frame. The words the core changes are at these places.
struct CubeList {
    std::vector<std::uint32_t> words;
    std::size_t frame_buffer = 0, world = 0;  // one word; twelve
};

inline CubeList cube_list(std::uint32_t vertices, std::uint32_t texture, std::uint32_t clear) {
    CubeList l;
    const auto cmd = [&](unsigned command, std::uint32_t arg = 0) {
        l.words.push_back(command << 24 | (arg & 0xFFFFFF));
    };
    const auto f = [&](unsigned command, float v) { cmd(command, bits(v) >> 8); };
    const auto matrix = [&](unsigned number, unsigned data, std::initializer_list<float> values) {
        cmd(number, 0);
        for (const float v : values)
            f(data, v);
    };
    cmd(gc::base, (kLoad & kPhys) >> 24 << 16);
    l.frame_buffer = l.words.size();
    cmd(gc::fbp, kPicture0);
    cmd(gc::fbw, 512);
    cmd(gc::fpf, 3);
    cmd(gc::zbp, kDepth);
    cmd(gc::zbw, 512);
    cmd(gc::region1, 0);
    cmd(gc::region2, 479 | 271 << 10);
    cmd(gc::scissor1, 0);
    cmd(gc::scissor2, 479 | 271 << 10);
    cmd(gc::minz, 0);
    cmd(gc::maxz, 0xFFFF);
    cmd(gc::shade, 1);
    // The picture and the depth emptied: two corners in through mode.
    cmd(gc::cmode, 1 | 7 << 8);
    cmd(gc::vtype, 7u << 2 | 3u << 7 | 1u << 23);
    cmd(gc::vadr, clear);
    cmd(gc::prim, 6u << 16 | 2);
    cmd(gc::cmode, 0);
    // The nearer the larger depth.
    cmd(gc::zte, 1);
    cmd(gc::ztest, 7);
    cmd(gc::zmsk, 0);
    cmd(gc::cle, 1);
    cmd(gc::offsetx, (2048 - 240) * 16);
    cmd(gc::offsety, (2048 - 136) * 16);
    f(gc::sx, 240);
    f(gc::sy, -136);
    f(gc::sz, -32767);
    f(gc::tx, 2048);
    f(gc::ty, 2048);
    f(gc::tz, 32767);
    cmd(gc::worldn, 0);
    l.world = l.words.size();
    for (int i = 0; i < 12; i++)
        f(gc::worldd, i == 0 || i == 4 || i == 8 ? 1.0f : 0.0f);
    matrix(gc::viewn, gc::viewd, {1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0});
    // 60 degrees from top to bottom, from 1 to 10 away. Column by column.
    const float focal = 1 / std::tan(kPi / 6);
    const float near_at = 1;
    const float far_at = 10;
    matrix(gc::projn, gc::projd,
           {focal * 272 / 480, 0, 0, 0, 0, focal, 0, 0, 0, 0, (near_at + far_at) / (near_at - far_at), -1, 0, 0,
            2 * near_at * far_at / (near_at - far_at), 0});
    cmd(gc::tme, 1);
    cmd(gc::tbp0, texture);
    cmd(gc::tbw0, texture >> 24 << 16 | 64);
    cmd(gc::tsize0, 6 | 6 << 8);
    cmd(gc::tpf, 3);
    cmd(gc::tmode, 0);
    cmd(gc::tfunc, 0 | 1 << 8);    // modulate, with the alpha
    cmd(gc::tfilter, 1 | 1 << 8);  // linear
    cmd(gc::twrap, 1 | 1 << 8);    // clamp
    cmd(gc::tmap, 0);
    f(gc::su, 1);
    f(gc::sv, 1);
    f(gc::tu, 0);
    f(gc::tv, 0);
    cmd(gc::vtype, 3u | 7u << 2 | 3u << 7);
    cmd(gc::vadr, vertices);
    cmd(gc::prim, 3u << 16 | kCubeVertices);
    cmd(gc::finish);
    cmd(gc::end);
    return l;
}

// The cube turning about its own x and then about the upright, one step a picture, 4.5 away.
//  - by_vector_unit false: the matrix is the graphics engine's world matrix, from the FPU,
//    which turns the sine and cosine on by a step each picture; it halts until the vertical blank
//    is pending, which it then writes off (no interrupt is taken).
//  - true: the matrix is made by the vector unit (vrot, vmmul), which also transforms the 36
//    vertices with vtfm4; the graphics engine gets them placed. The vertical blank is an
//    interrupt, counted by the handler.
// s0: where the next picture is drawn. s3: vertical blanks taken. s4: pictures shown.
inline Bytes cube(bool by_vector_unit) {
    Asm a(kLoad);
    a.label("texture");
    for (const std::uint32_t w : cube_texture())
        a.word(w);
    const std::vector<std::uint32_t> vertices = cube_vertices();
    a.label("cube");
    for (const std::uint32_t w : vertices)
        a.word(w);
    a.label("placed");  // the same, for the vector unit to write the positions of
    for (const std::uint32_t w : vertices)
        a.word(w);
    a.label("clear");
    for (const float x : {0.0f, 480.0f}) {
        a.word(0x00402010);
        a.word(bits(x));
        a.word(bits(x != 0.0f ? 272.0f : 0.0f));
        a.word(bits(0));
    }
    a.label("blanks");
    a.word(0);
    const CubeList list = cube_list(a.address_of(by_vector_unit ? "placed" : "cube") & kPhys,
                                    a.address_of("texture") & kPhys, a.address_of("clear") & kPhys);
    a.label("list");
    for (const std::uint32_t w : list.words)
        a.word(w);

    constexpr float kDegree = kPi / 180;
    a.label("start");
    a.li(s0, kPicture0);
    a.li(s1, kUncached | (a.address_of("list") & kPhys));
    if (!by_vector_unit) {
        // f20, f21: cosine and sine of the yaw; f22, f23 of the pitch; f24-f27 of the steps.
        const float start[8] = {std::cos(kYaw * kDegree),       std::sin(kYaw * kDegree),
                                std::cos(kPitch * kDegree),     std::sin(kPitch * kDegree),
                                std::cos(kYawStep * kDegree),   std::sin(kYawStep * kDegree),
                                std::cos(kPitchStep * kDegree), std::sin(kPitchStep * kDegree)};
        for (int i = 0; i < 8; i++) {
            a.li(t0, bits(start[i]));
            a.mtc1(t0, 20 + i);
        }
        // How far it is away stays in the view matrix: its twelfth number.
        const auto view_z = static_cast<std::uint32_t>(list.world + 12 + 1 + 11);
        set(a, (a.address_of("list") & kPhys) + 4 * view_z, gc::viewd << 24 | bits(-kDistance) >> 8);
        set(a, pspmap::interrupts + 0x08, 1u << pspirq::vblank);
        a.li(t0, 0x70000400);  // IP2 ends a halt
        a.mtc0(t0, 12);
    } else {
        // S000 the yaw, S010 the pitch, in quarter turns; f20-f23 their values and steps.
        const float turns[4] = {kYaw / 90, kPitch / 90, kYawStep / 90, kPitchStep / 90};
        for (int i = 0; i < 4; i++) {
            a.li(t0, bits(turns[i]));
            a.mtc1(t0, 20 + i);
        }
        const auto view_z = static_cast<std::uint32_t>(list.world + 12 + 1 + 11);
        set(a, (a.address_of("list") & kPhys) + 4 * view_z, gc::viewd << 24);  // the move is in the vertices
        // The interrupt of the vertical blank.
        a.la(t0, "handler");
        a.mtc0(t0, 25);
        set(a, pspmap::interrupts + 0x08, 1u << pspirq::vblank);
        a.li(t0, 0x70000401);  // the coprocessors, IP2, interrupts on
        a.mtc0(t0, 12);
        a.li(s3, 0);
    }
    display_on(a, kPicture1);

    a.label("frame");
    a.li(t0, gc::fbp << 24);
    a.or_(t0, t0, s0);
    a.sw(t0, static_cast<int>(4 * list.frame_buffer), s1);

    if (!by_vector_unit) {
        // world = upright turn x own turn, column by column:
        // (cy, 0, -sy), (sy sx, cx, cy sx), (sy cx, -sx, cy cx), (0, 0, 0)
        const auto out = [&](int fr, unsigned n) {
            a.mfc1(t0, fr);
            a.srl(t0, t0, 8);
            a.lui(t1, gc::worldd << 8);
            a.or_(t0, t0, t1);
            a.sw(t0, static_cast<int>(4 * (list.world + n)), s1);
        };
        out(20, 0);
        a.neg_s(1, 21);
        out(1, 2);
        a.mul_s(1, 21, 23);
        out(1, 3);
        out(22, 4);
        a.mul_s(1, 20, 23);
        out(1, 5);
        a.mul_s(1, 21, 22);
        out(1, 6);
        a.neg_s(1, 23);
        out(1, 7);
        a.mul_s(1, 20, 22);
        out(1, 8);
        // Both angles on by their steps.
        for (const auto& [c, s] : {std::pair{20, 24}, std::pair{22, 26}}) {
            const int sine = c + 1;
            const int step_cos = s;
            const int step_sin = s + 1;
            a.mul_s(2, c, step_cos);
            a.mul_s(3, sine, step_sin);
            a.sub_s(2, 2, 3);
            a.mul_s(3, sine, step_cos);
            a.mul_s(4, c, step_sin);
            a.add_s(sine, 3, 4);
            a.mov_s(c, 2);
        }
    } else {
        constexpr std::uint32_t vmidt = 0xF3830000;
        constexpr std::uint32_t vrot = 0xF3A00000;
        constexpr std::uint32_t vmmul = 0xF0000000;
        constexpr std::uint32_t vtfm4 = 0xF1800000;
        const int yaw = Asm::S(0, 0, 0);
        const int pitch = Asm::S(0, 1, 0);
        a.mfc1(t0, 20);
        a.mtv(t0, yaw);
        a.mfc1(t0, 21);
        a.mtv(t0, pitch);
        a.add_s(20, 20, 22);
        a.add_s(21, 21, 23);
        // Where vrot puts the cosine and the sine, and whether the sine is negated.
        const auto turn = [&](int column, int angle, unsigned cos_at, unsigned sin_at, bool negated) {
            a.v2(vrot | (cos_at | sin_at << 2 | (negated ? 16u : 0u)) << 16, 4, column, angle);
        };
        a.v1(vmidt, 4, Asm::M(1));  // about the upright
        turn(Asm::C(1, 0), yaw, 0, 2, true);
        turn(Asm::C(1, 2), yaw, 2, 0, false);
        a.v1(vmidt, 4, Asm::M(2));  // about its own x
        turn(Asm::C(2, 1), pitch, 1, 2, false);
        turn(Asm::C(2, 2), pitch, 2, 1, true);
        a.v3(vmmul, 4, Asm::M(3), Asm::M(1), Asm::M(2));
        // The fourth column: away from the eye.
        a.li(t0, bits(-kDistance));
        a.mtv(t0, Asm::S(3, 3, 2));
        a.li(t0, bits(1));
        a.mtv(t0, Asm::S(4, 0, 3));  // w of every vertex

        a.li(t2, kUncached | (a.address_of("cube") & kPhys));
        a.li(t3, kUncached | (a.address_of("placed") & kPhys));
        a.li(t4, kCubeVertices);
        a.label("vertex");
        for (int i = 0; i < 3; i++)
            a.lv_s(Asm::S(4, 0, i), 12 + 4 * i, t2);
        a.v3(vtfm4, 4, Asm::C(4, 1), Asm::M(3), Asm::C(4, 0));
        for (int i = 0; i < 3; i++)
            a.sv_s(Asm::S(4, 1, i), 12 + 4 * i, t3);
        a.addiu(t2, t2, kVertexWords * 4);
        a.addiu(t4, t4, -1);
        a.bne(t4, zero, "vertex");
        a.addiu(t3, t3, kVertexWords * 4);
    }

    // The list, and the wait for the engine.
    a.li(t2, kUncached | pspmap::ge);
    a.li(t0, a.address_of("list") & kPhys);
    a.sw(t0, 0x108, t2);
    a.sw(zero, 0x10C, t2);
    a.li(t0, 1);
    a.sw(t0, 0x100, t2);
    a.label("drawing");
    a.lw(t0, 0x100, t2);
    a.andi(t0, t0, 1);
    a.bne(t0, zero, "drawing");
    a.nop();

    // The vertical blank.
    if (!by_vector_unit) {
        a.li(t2, kUncached | pspmap::interrupts);
        a.li(t3, 1u << pspirq::vblank);
        a.sw(t3, 0, t2);  // the one that has been
        a.label("blank");
        a.lw(t0, 0, t2);
        a.and_(t0, t0, t3);
        a.bne(t0, zero, "seen");
        a.nop();
        a.halt();
        a.b("blank");
        a.nop();
        a.label("seen");
    } else {
        a.li(t2, kUncached | (a.address_of("blanks") & kPhys));
        a.li(t3, 1);
        // Off while looking, so that the blank cannot slip in between the look and the halt.
        a.label("blank");
        a.mtic(zero);
        a.lw(t0, 0, t2);
        a.bne(t0, s3, "taken");
        a.nop();
        a.halt();
        a.mtic(t3);
        a.b("blank");
        a.nop();
        a.label("taken");
        a.mtic(t3);
        a.move(s3, t0);
    }

    // Show what was drawn, and draw the next into the other.
    a.li(t0, kEdram);
    a.or_(t0, t0, s0);
    a.li(t2, kUncached | pspmap::dmacplus);
    a.sw(t0, 0x100, t2);
    a.lui(t0, kPicture1 >> 16);
    a.ori(t0, t0, kPicture1 & 0xFFFF);
    a.xor_(s0, s0, t0);
    a.b("frame");
    a.addiu(s4, s4, 1);

    a.label("handler");
    a.li(k0, kUncached | pspmap::interrupts);
    a.li(k1, 1u << pspirq::vblank);
    a.sw(k1, 0, k0);
    a.li(k0, kUncached | (a.address_of("blanks") & kPhys));
    a.lw(k1, 0, k0);
    a.addiu(k1, k1, 1);
    a.sw(k1, 0, k0);
    a.eret();
    return program_of(a);
}

// ---------------------------------------------------------------- (d) a call of the ARM

// Two calls on pipe 0: the pair {mode << 16 | command, address of the request} at SRAM 0x800,
// line 4 raised; the answer at 0x840 when the ARM raises line 7. The first call asks for a
// colour and shows it; the second carries back what else the answer held, plus one.
constexpr std::uint32_t kCallMode = 1, kAskColour = 0x10, kTellBack = 0x11, kSram = 0xBFC00000;

inline Bytes call_arm() {
    Asm a(kLoad);
    a.label("request");
    a.word(480);
    a.word(272);

    const auto call = [&](const std::string& name, std::uint32_t command) {
        a.li(t2, kSram + 0x800);
        a.li(t0, kCallMode << 16 | command);
        a.sw(t0, 0, t2);
        a.li(t0, a.address_of("request") & kPhys);
        a.sw(t0, 4, t2);
        a.li(t2, kUncached | pspmap::lines);
        a.li(t0, 1u << 4);
        a.sw(t0, 0x20, t2);    // from 0 to 1 raises it
        a.sw(zero, 0x20, t2);  // and back, for the next
        a.li(t3, 1u << 7);
        a.label(name);
        a.lw(t0, 0, t2);
        a.and_(t0, t0, t3);
        a.bne(t0, zero, name + "_answered");
        a.nop();
        a.halt();
        a.b(name);
        a.nop();
        a.label(name + "_answered");
        a.sw(t3, 0, t2);  // written off
    };

    a.label("start");
    set(a, pspmap::lines + 0x08, 1u << 7);
    set(a, pspmap::interrupts + 0x08, 1u << pspirq::lines);
    a.li(t0, 0x70000400);  // IP2 ends a halt; it is not taken
    a.mtc0(t0, 12);
    call("first", kAskColour);
    a.li(t2, kSram + 0x840);
    a.lw(s0, 0, t2);
    a.lw(s1, 4, t2);
    fill(a, "screen", kPicture0, 480, s0);
    display_on(a, kPicture0);
    a.li(t2, kUncached | (a.address_of("request") & kPhys));
    a.addiu(s1, s1, 1);
    a.sw(s1, 0, t2);
    call("second", kTellBack);
    a.label("done");
    a.halt();
    a.b("done");
    a.nop();
    return program_of(a);
}

// ---------------------------------------------------------------- in the console

// What the ARM's side of the test below puts into the SRAM as the boot program: the core
// starts in it at 0xBFC00000. It takes the challenge the ARM left at 0xFC0, mails it back
// turned over at 0x800 and raises line 4; sleeps until the ARM's line 7; fills the picture
// with the colour of the answer at 0x840 and switches the display on; and raises line 4
// again once a picture has gone out. s1: interrupts taken.
inline Bytes console_boot() {
    constexpr std::uint32_t kBoot = 0xBFC00000;
    constexpr std::uint32_t kHandler = kBoot + 0x400;
    Asm a(kBoot);
    const auto line4 = [&] {
        set(a, pspmap::lines + 0x20, 1u << 4);
        set(a, pspmap::lines + 0x20, 0);
    };
    a.li(t0, kHandler);
    a.mtc0(t0, 25);
    set(a, pspmap::lines + 0x08, 1u << 7);
    set(a, pspmap::interrupts + 0x08, 1u << pspirq::lines);
    a.li(t0, 0x10000401);  // coprocessor 0, IP2, interrupts on
    a.mtc0(t0, 12);
    a.li(s1, 0);
    a.li(t2, kBoot + 0x800);
    a.lw(t1, 0xFC0 - 0x800, t2);
    a.nor(t1, t1, zero);
    a.sw(t1, 0, t2);
    line4();
    a.label("wait");
    a.mtic(zero);  // so that the interrupt is not taken between the look and the halt
    a.bne(s1, zero, "answered");
    a.nop();
    a.halt();
    a.li(t0, 1);
    a.mtic(t0);
    a.b("wait");
    a.nop();
    a.label("answered");
    a.li(t2, kBoot + 0x840);
    a.lw(s0, 0, t2);
    fill(a, "screen", kPicture0, 480, s0);
    display_on(a, kPicture0);
    a.li(t2, kUncached | (pspmap::lcdc + 0x50));
    a.label("blank");
    a.lw(t0, 0, t2);
    a.beq(t0, zero, "blank");
    a.nop();
    line4();
    a.label("done");
    a.halt();
    a.b("done");
    a.nop();
    a.org(kHandler);
    a.li(k0, kUncached | pspmap::lines);
    a.li(k1, 1u << 7);
    a.sw(k1, 0, k0);  // written off
    a.addiu(s1, s1, 1);
    a.eret();
    return a.bytes();
}

// Sets the system time going as fast as it can, 0.3 ps to a tick, counts its start at 0x08000100
// and sleeps.
inline Bytes sleeper() {
    Asm a(0xBFC00000);
    set(a, pspmap::system_time + 0x0C, 0xFFFF);
    set(a, pspmap::system_time + 0x08, 1);
    a.li(t0, kUncached | (pspmap::main + 0x100));
    a.lw(t1, 0, t0);
    a.addiu(t1, t1, 1);
    a.sw(t1, 0, t0);
    a.label("asleep");
    a.halt();
    a.b("asleep");
    a.nop();
    return a.bytes();
}

// The PSP's end of all that the ARM's driver does, for the console's SRAM: a call (line 4) with
// the challenge turned over at 0x800; its answer (line 7) shown as the picture and sent back
// turned over at 0x844, and line 7 for that; the wait for the ARM's display (line 10, both
// ways); two interrupts of the ARM's (line 17), whose word at 0x8C8 it clears; and then it
// writes to main memory for ever, so that it is busy when it is switched off. At 0x08000104: the lines seen.
inline Bytes driver_partner() {
    constexpr std::uint32_t kBoot = 0xBFC00000;
    constexpr std::uint32_t kHandler = kBoot + 0x500;
    Asm a(kBoot);
    unsigned waits = 0;
    const auto raise = [&](unsigned line) {
        set(a, pspmap::lines + 0x20, 1u << line);
        set(a, pspmap::lines + 0x20, 0);
    };
    // Sleeps until `reg` & mask is all of the mask, or `reg` is `mask` itself.
    const auto wait = [&](int reg, std::uint32_t mask, bool whole) {
        const std::string n = std::to_string(waits++);
        a.li(t2, mask);
        a.label("wait" + n);
        a.mtic(zero);
        if (whole) {
            a.move(t1, reg);
        } else {
            a.and_(t1, reg, t2);
        }
        a.beq(t1, t2, "over" + n);
        a.nop();
        a.halt();
        a.li(t0, 1);
        a.mtic(t0);
        a.b("wait" + n);
        a.nop();
        a.label("over" + n);
        a.li(t0, 1);
        a.mtic(t0);
    };
    a.li(t0, kHandler);
    a.mtc0(t0, 25);
    a.li(s1, 0);
    a.li(s2, 0);
    set(a, pspmap::lines + 0x08, 0xFFFF07F0);
    set(a, pspmap::interrupts + 0x08, 1u << pspirq::lines);
    a.li(t0, 0x10000401);  // coprocessor 0, IP2, interrupts on
    a.mtc0(t0, 12);
    a.li(t2, kBoot + 0x800);
    a.lw(t1, 0xFC0 - 0x800, t2);
    a.nor(t1, t1, zero);
    a.sw(t1, 0, t2);
    raise(4);
    wait(s1, 1u << 4 | 1u << 7, false);
    a.li(t2, kBoot + 0x840);
    a.lw(s0, 0, t2);
    a.nor(t1, s0, zero);
    a.sw(t1, 4, t2);
    raise(7);
    raise(10);
    wait(s1, 1u << 10, false);
    wait(s2, 2, true);
    fill(a, "screen", kPicture0, 480, s0);
    display_on(a, kPicture0);
    a.li(t0, kUncached | (pspmap::main + 0x100));
    a.sw(s1, 4, t0);
    a.label("busy");
    a.addiu(t1, t1, 1);
    a.b("busy");
    a.sw(t1, 0, t0);
    a.org(kHandler);
    a.li(k0, kUncached | pspmap::lines);
    a.lw(k1, 0, k0);
    a.sw(k1, 0, k0);  // written off
    a.or_(s1, s1, k1);
    a.srl(k1, k1, 16);
    a.beq(k1, zero, "out");
    a.nop();
    a.addiu(s2, s2, 1);
    a.li(k0, kBoot + 0x800);
    a.sw(zero, 0xC8, k0);
    a.label("out");
    a.eret();
    return a.bytes();
}

// The four, by name.
inline std::vector<std::pair<std::string, Bytes>> all_programs() {
    return {{"bars", colour_bars()}, {"cube", cube(false)}, {"cube-vfpu", cube(true)}, {"call-arm", call_arm()}};
}

}  // namespace vitaemu::pspprograms
