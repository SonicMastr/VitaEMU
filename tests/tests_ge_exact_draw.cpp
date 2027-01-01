// Tests of the graphics engine as --psp-exact has it. The numbers that a PSP was asked for are those of
// PPSSPP: "Copyright (c) 2012- PPSSPP Project", GPL 2.0 or later (unittest/TestGEMath.cpp and the pages of
// https://www.ppsspp.org/docs/psp-hardware/gpu/); the others are worked out from its rules by hand.
#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <random>
#include <set>

#include "ge_rig.h"
#include "hw/psp/ge_exact.h"

namespace vitaemu {

using namespace ge_test;

namespace {

struct Exact : Rig {
    explicit Exact(unsigned workers = 2) : Rig(workers, true) {}
    // The depth at a pixel, through the order that it is stored in for a frame buffer of 8888.
    std::uint16_t deep(int x, int y) const {
        return at16(ge->mirrored(kDepth + static_cast<std::uint32_t>(y * 512 + x) * 2, true));
    }
};

// ---- sprites

// A texture whose texel n across has n in its lowest byte.
void ramp(Rig& r, unsigned log_w, bool linear) {
    std::vector<std::uint32_t> texels(1024);
    for (std::uint32_t i = 0; i < 1024; i++)
        texels[i] = 0xFF000000 | (i & 0xFF);
    r.texture(r.store(texels), log_w, 0, 1u << log_w);
    r.cmd(c::tfilter, linear ? 0x101 : 0);
}

TEST(ge_exact_sprites) {
    // A slope is a product with the reciprocal of the whole area, which is a little short for most: then the middle
    // of a pixel is a little before that of its texel, and two of them mix.
    struct Case {
        int x0, y0, x1, y1, u0, u1;
        unsigned log_w;
        bool exact;
    };
    for (const Case& t : {Case{0, 0, 64, 64, 37, 101, 9, true},
                          {0, 0, 16, 272, 37, 53, 9, false},
                          {0, 0, 480, 16, 37, 517, 9, false},
                          {0, 0, 64, 272, 1, 129, 10, false},
                          {192, 0, 240, 272, 385, 481, 10, false},
                          {0, 0, 64, 128, 1, 129, 8, true}}) {
        const int step = (t.u1 - t.u0) / (t.x1 - t.x0);
        Exact r;
        ramp(r, t.log_w, step == 1);
        r.textured(kSprites, {{float(t.u0), 0, kWhite, float(t.x0), float(t.y0), 0},
                              {float(t.u1), 1, kWhite, float(t.x1), float(t.y1), 0}});
        r.run();
        int less = 0;
        int other = 0;
        for (int y = t.y0; y < t.y1; y++) {
            for (int x = t.x0; x < t.x1; x++) {
                // Two texels to a pixel: its middle is where one ends.
                const int right = t.u0 + (x - t.x0) * step + (step == 2 ? 1 : 0);
                const int got = static_cast<int>(r.rgb(x, y));
                less += got == ((right - 1) & 255);
                other += got != (right & 255) && got != ((right - 1) & 255) && (right & 255) != 0;
            }
        }
        CHECK(other == 0);
        CHECK(t.exact ? less == 0 : less > (t.x1 - t.x0) * (t.y1 - t.y0) / 2);
    }
    // A bar of 480 by 33 with 280 by 20 texels: its row 16 is on the edge between two of them, and a sprite falls to
    // the one, a triangle that starts at the bottom to the other.
    std::vector<std::uint32_t> rows(512 * 32);
    for (std::uint32_t i = 0; i < rows.size(); i++)
        rows[i] = 0xFF000000 | i / 512;
    for (const bool triangles : {false, true}) {
        Exact r;
        r.texture(r.store(rows), 9, 5, 512);
        if (triangles) {
            r.textured(kTriangles,
                       {{0, 20, kWhite, 0, 33, 0}, {280, 20, kWhite, 480, 33, 0}, {280, 0, kWhite, 480, 0, 0}});
        } else {
            r.textured(kSprites, {{0, 0, kWhite, 0, 0, 0}, {280, 20, kWhite, 480, 33, 0}});
        }
        r.run();
        CHECK(r.rgb(400, 16) == (triangles ? 10u : 9u));
        CHECK(r.rgb(400, 15) == 9 && r.rgb(400, 17) == 10);
    }
    // Which columns and rows: from a sixteenth of a pixel sooner at the left than at the top.
    const auto edge = [](float x0, float y0, float x1, float y1) {
        Exact r;
        r.rect(x0, y0, x1, y1, kWhite);
        r.run();
        return r.shown(3, 3);
    };
    CHECK(edge(9 / 16.0f, 9 / 16.0f, 3, 3) == "...\n###\n###\n");
    CHECK(edge(10 / 16.0f, 8 / 16.0f, 3, 3) == ".##\n.##\n.##\n");
    CHECK(edge(0, 0, 40 / 16.0f, 41 / 16.0f) == "##.\n##.\n###\n" ||
          edge(0, 0, 40 / 16.0f, 41 / 16.0f) == "##.\n##.\n##.\n");
    // From the bottom left to the top right the first row is as the first column.
    CHECK(edge(0, 3, 3, 9 / 16.0f) == "###\n###\n###\n");
    CHECK(edge(3, 3, 0, 9 / 16.0f) == "...\n###\n###\n");
}

// ---- triangles

TEST(ge_exact_triangles) {
    // The pixels are those of the other way of drawing: both have the middle of a pixel on a left or a top side inside.
    std::mt19937 random(3);
    const auto place = [&](int most) {
        return static_cast<float>(static_cast<int>(random() % (static_cast<unsigned>(most) * 16)) - 160) / 16;
    };
    for (int n = 0; n < 40; n++) {
        std::vector<Flat> v;
        v.reserve(3);
        for (int i = 0; i < 3; i++)
            v.push_back({kWhite, place(500), place(290), 0});
        Rig plain;
        Exact exact;
        for (Rig* r : {&plain, static_cast<Rig*>(&exact)}) {
            r->flat(kTriangles, v);
            r->run();
        }
        CHECK(plain.vram->bytes().size() == exact.vram->bytes().size() && plain.count(kWhite) == exact.count(kWhite));
        CHECK(std::equal(plain.vram->bytes().begin(), plain.vram->bytes().begin() + 512 * 272 * 4,
                         exact.vram->bytes().begin()));
    }
    // One of more than 2730 rows: along its longest side the first of four pixels goes by the last.
    for (const bool left : {true, false}) {
        Rig plain;
        Exact exact;
        for (Rig* r : {&plain, static_cast<Rig*>(&exact)}) {
            r->flat(kTriangles,
                    {{kWhite, 0, -1400, 0}, {kWhite, 400, 1400, 0}, {kWhite, left ? 460.0f : -60.0f, 0, 0}});
            r->run();
        }
        int more = 0;
        for (int y = 0; y < 272; y++) {
            for (int x = 0; x < 480; x++) {
                // The side from (0, -1400) to (400, 1400).
                const bool ends = left ? x % 4 == 0 : x % 4 == 3;
                const int other = left ? x + 3 : x - 3;
                const bool there = plain.rgb(x, y) != 0;
                const bool expected = there || (ends && other < 480 && plain.rgb(other, y) != 0);
                CHECK((exact.rgb(x, y) != 0) == expected);
                more += expected && !there;
            }
        }
        CHECK(more > 100);
    }
    // Colours go across without rounding up: a third of each corner's is 84 and a bit, or 85.
    Exact r;
    r.flat(kTriangles, {{kRed, 0.5f, 0.5f, 0}, {kGreen, 30.5f, 0.5f, 0}, {kBlue, 0.5f, 30.5f, 0}});
    r.run();
    for (const int shift : {0, 8, 16})
        CHECK((r.rgb(10, 10) >> shift & 0xFF) == 84 || (r.rgb(10, 10) >> shift & 0xFF) == 85);
    CHECK(r.rgb(0, 0) == 0x0000FF);
    // The depth of a corner is there exactly where planes start: at the leftmost.
    Exact deep;
    deep.cmd(c::zte, 1);
    deep.cmd(c::ztest, 1);
    deep.flat(kTriangles, {{kWhite, 0.5f, 0.5f, 1000}, {kWhite, 100.5f, 0.5f, 60000}, {kWhite, 0.5f, 100.5f, 7}});
    deep.run();
    CHECK(deep.deep(0, 0) == 1000);
    CHECK(deep.deep(10, 0) == 1000 + 5900 || deep.deep(10, 0) == 1000 + 5899);
}

// ---- lines

TEST(ge_exact_lines) {
    // The alpha that the smooth edge of a line has: what the engine gave for these, ends in sixteenths of a pixel.
    struct Case {
        float x0, y0, x1, y1;
        int x, y;
        unsigned alpha;
    };
    for (const Case& t : {Case{5832, 1205, 6108, 1039, 364, 75, 80},
                          {2470, 191, 2544, 154, 158, 9, 31},
                          {2470, 191, 2544, 154, 156, 10, 31},
                          {328, 240, 198, 171, 13, 11, 73},
                          {7310, 112, 7502, 157, 461, 8, 22},
                          {5529, 766, 5559, 569, 347, 37, 37},
                          {4038, 929, 4232, 1136, 253, 59, 71},
                          {2801, 1456, 2632, 1657, 172, 94, 31},
                          {1616, 2013, 1699, 1796, 101, 124, 127},
                          {2279, 2535, 2310, 2229, 144, 141, 40},
                          {7629, 2356, 7550, 2350, 474, 147, 20},
                          {6299, 2652, 6609, 2836, 403, 171, 109},
                          {4407, 3243, 4531, 3239, 275, 202, 80}}) {
        Exact r;
        r.cmd(c::aae, 1);
        // White times its alpha, over nothing.
        r.cmd(c::abe, 1);
        r.cmd(c::blend, 2 | 10 << 4);
        r.cmd(c::fixb, 0);
        r.flat(kLines, {{kWhite, t.x0 / 16.0f, t.y0 / 16.0f, 0}, {kWhite, t.x1 / 16.0f, t.y1 / 16.0f, 0}});
        r.run();
        CHECK(r.rgb(t.x, t.y) == t.alpha * 0x010101);
    }
    const auto line = [](float x0, float y0, float x1, float y1) {
        Exact r;
        r.flat(kLines, {{kWhite, x0, y0, 0}, {kWhite, x1, y1, 0}});
        r.run();
        return r.shown(5, 3);
    };
    // A pixel is drawn where the line leaves the diamond round its middle: not the last one.
    CHECK(line(0.5f, 0.5f, 4.5f, 0.5f) == "####.\n.....\n.....\n");
    CHECK(line(4.5f, 0.5f, 0.5f, 0.5f) == ".####\n.....\n.....\n");
    CHECK(line(0.5f, 0.5f, 2.5f, 2.5f) == "#....\n.#...\n.....\n");
    CHECK(line(1.2f, 1.4f, 1.4f, 1.6f) == ".....\n.....\n.....\n");  // stays inside
    CHECK(line(1.5f, 1.5f, 1.5f, 1.5f) == ".....\n.....\n.....\n");
    // The upper corner of the diamond counts for a line that goes across, the lower one does not.
    CHECK(line(0, 1, 5, 1) == ".....\n#####\n.....\n");
    CHECK(line(2, 0, 2, 3) == "..#..\n..#..\n..#..\n");
    // Pieces one after the other draw each pixel once.
    Exact strip;
    strip.cmd(c::abe, 1);
    strip.cmd(c::blend, 10 | 10 << 4);
    strip.cmd(c::fixa, 0xFFFFFF);
    strip.cmd(c::fixb, 0xFFFFFF);
    std::vector<Flat> v;
    for (int i = 0; i <= 20; i++)
        v.push_back({0xFF010101, 10 + static_cast<float>(i) * 7.3f, 20 + static_cast<float>(i) * 2.1f, 0});
    strip.flat(kLineStrip, v);
    strip.run();
    CHECK(strip.count(0x010101) >= 145 && strip.count(0) + strip.count(0x010101) == 480 * 272);
}

// ---- a pixel

TEST(ge_exact_pixels) {
    const auto over = [](std::uint32_t ground, std::uint32_t color, const std::function<void(Rig&)>& set) {
        Exact r;
        r.clear(ground);
        set(r);
        r.rect(0, 0, 1, 1, color);
        r.run();
        return r.at(0, 0);
    };
    constexpr std::uint32_t ground = 0x40204060;
    const auto blend = [&](std::uint32_t color, std::uint32_t how, std::uint32_t fix = 0xFFFFFF) {
        return over(ground, color,
                    [=](Rig& r) {
                        r.cmd(c::abe, 1);
                        r.cmd(c::blend, how);
                        r.cmd(c::fixa, fix);
                        r.cmd(c::fixb, fix);
                    }) &
               0xFFFFFF;
    };
    // Each of the two parts is ((2 c + 1)(2 f + 1)) >> 10.
    CHECK(blend(0x99102030, 2 | 3 << 4) == 0x162C43);
    CHECK(blend(0x99102030, 6 | 7 << 4) == 0x0D1A27);  // 255 less twice 0x99 is below 0: it is taken off
    CHECK(blend(0x99102030, 10 | 10 << 4) == 0x306090);
    CHECK(blend(0x993264C8, 1 | 1 << 8) == 0x263231);
    CHECK(blend(0x99102030, 11 | 15 << 4) == 0x306090);  // more fixed colours
    CHECK(blend(0x99102030, 0 | 6 << 8) == 0x102030 &&
          blend(0x99102030, 0 | 7 << 8) == 0x102030);  // no equation, no blending
    // Alpha is tested before the fog, the colour after it. The alpha of the picture stays.
    const auto fogged = [](std::uint32_t color, const std::function<void(Rig&)>& set) {
        Exact r;
        r.camera();
        r.cmd(c::fge, 1);
        r.cmd(c::fc, 0xFFC80A);
        r.f(c::fog1, 1);
        r.f(c::fog2, 100.0f / 256);
        set(r);
        r.draw(kColor | kPosF, kSprites, std::vector<Flat>{{color, -1, 1, 0}, {color, 1, -1, 0}});
        r.run();
        return r.rgb(10, 10);
    };
    CHECK(fogged(0xFF3264C8, [](Rig&) {}) == 0xAEA155);
    CHECK(fogged(0xFF3264C8, [](Rig& r) {
              r.cmd(c::cte, 1);
              r.cmd(c::ctest, 2);
              r.cmd(c::cref, 0xAEA155);
              r.cmd(c::cmsk, 0xFFFFFF);
          }) == 0xAEA155);
    CHECK(fogged(0xFF3264C8, [](Rig& r) {
              r.cmd(c::cte, 1);
              r.cmd(c::ctest, 2);
              r.cmd(c::cref, 0x3264C8);
              r.cmd(c::cmsk, 0xFFFFFF);
          }) == 0);
    // Dither goes on before the colour is held to 255, and stays when clearing.
    const auto dithered = [](Rig& r) {
        r.cmd(c::dte, 1);
        r.cmd(c::dith1, 0x000D);
    };  // 3 less
    CHECK(over(ground, 0xFF10FF01, dithered) == 0x400DFC00);
    CHECK(over(ground, 0xFF10FF01, [&](Rig& r) {
              dithered(r);
              r.cmd(c::abe, 1);
              r.cmd(c::blend, 10 | 10 << 4);
              r.cmd(c::fixa, 0xFFFFFF);
              r.cmd(c::fixb, 0xFFFFFF);
          }) == 0x402DFF5E);  // 0xFF + 0x40 - 3 is still past the end
    CHECK(over(ground, 0xFF10FF01, [&](Rig& r) {
              dithered(r);
              r.cmd(c::cmode, 1 | 7 << 8);
          }) == 0xFF0DFC00);
    // The stencil of 4 bits goes by 0x10, and does not go round.
    const auto stencil = [&](std::uint32_t was, unsigned op) {
        Exact r;
        r.cmd(c::fpf, 2);
        r.clear(was);
        r.cmd(c::ste, 1);
        r.cmd(c::stest, 1);
        r.cmd(c::sop, op << 16);
        r.rect(0, 0, 1, 1, 0);
        r.run();
        return r.at16(0) >> 12;
    };
    CHECK(stencil(0x50000000, 4) == 6 && stencil(0xF0000000, 4) == 15 && stencil(0x50000000, 5) == 4 &&
          stencil(0, 5) == 0);
    // The texture functions, twice as bright too: they are not halved in between.
    const auto function = [](std::uint32_t tfunc) {
        Exact r;
        r.texture(r.store(std::vector<std::uint32_t>(4, 0x800141C1)), 1, 1, 2);
        r.cmd(c::tfunc, tfunc);
        r.cmd(c::tec, 0xFF0000);
        r.textured(kSprites, {{0, 0, 0xFF818181, 0, 0, 0}, {2, 2, 0xFF818181, 2, 2, 0}});
        r.run();
        return r.rgb(0, 0);
    };
    CHECK(function(0) == 0x002162 && function(0 | 1 << 16) == 0x0142C4);
    CHECK(function(1) == 0x0141C1 && function(1 | 1 << 16) == 0x0282FF);
    CHECK(function(1 | 1 << 8) == 0x4161A1 && function(1 | 1 << 8 | 1 << 16) == 0x82C2FF);
    CHECK(function(2) == 0x816020 && function(2 | 1 << 16) == 0xFFC140);
    CHECK(function(4) == 0x82C2FF && function(7) == 0x82C2FF && function(4 | 1 << 16) == 0xFFFFFF);
}

// ---- textures

TEST(ge_exact_textures) {
    // Which level: by the exponent and three bits after it, and half a level makes the next one. Two levels, red and
    // green.
    const auto shown = [](float per_pixel, std::uint32_t filter, int bias, unsigned mode = 0, float slope = 0) {
        Exact r;
        r.texture(r.store(std::vector<std::uint32_t>(128 * 128, 0xFF0000FF)), 7, 7, 128);
        const Addr next = r.store(std::vector<std::uint32_t>(64 * 64, 0xFF00FF00));
        r.cmd(c::tbp0 + 1, next);
        r.cmd(c::tbw0 + 1, (next >> 24 << 16) | 64);
        r.cmd(c::tsize0 + 1, 6 | 6 << 8);
        r.cmd(c::tmode, 1 << 16);
        r.cmd(c::tfilter, filter);
        r.cmd(c::tlevel, mode | static_cast<std::uint32_t>(bias & 0xFF) << 16);
        r.f(c::tslope, slope);
        r.textured(kSprites, {{0, 0, kWhite, 0, 0, 0}, {64 * per_pixel, 64 * per_pixel, kWhite, 64, 64, 0}});
        r.run();
        return r.rgb(5, 5);
    };
    CHECK(shown(1.5f, 4, 0) == 0x00FF00 && shown(1.5f, 4, -1) == 0x0000FF);
    CHECK(shown(1.25f, 4, 0) == 0x0000FF && shown(1.25f, 4, 4) == 0x00FF00);
    CHECK(shown(1.5f, 6, 0) == 0x007F7F && shown(1.25f, 6, 0) == 0x003FBF && shown(2, 6, 0) == 0x00FF00);
    CHECK(shown(1.5f, 2, 0) == 0x0000FF && shown(1.5f, 3, 0) == 0x0000FF);  // without levels
    CHECK(shown(1, 4, 8, 1) == 0x00FF00 && shown(1, 4, 7, 1) == 0x0000FF && shown(4, 4, 7, 3) == 0x0000FF);
    CHECK(shown(1, 4, 0, 2, 1) == 0x00FF00 && shown(1, 4, 0, 2, 0.5f) == 0x0000FF);  // a slope of 1 is the second level
    {
        // Larger than 512: the coordinates are of the whole, and what is past 512 is not there.
        std::vector<std::uint32_t> texels(1024);
        for (std::uint32_t i = 0; i < 1024; i++)
            texels[i] = 0xFF000000 | i;
        for (const bool clamped : {false, true}) {
            Exact r;
            r.texture(r.store(texels), 10, 0, 1024);
            r.cmd(c::twrap, clamped ? 0x101 : 0);
            r.textured(kSprites, {{500, 0, kWhite, 0, 0, 0}, {516, 1, kWhite, 16, 16, 0}});
            r.run();
            CHECK(r.rgb(0, 0) == 500 && r.rgb(11, 0) == 511 && r.rgb(13, 0) == (clamped ? 511u : 1u));
        }
    }
    {
        // A palette for each level: the second one of 4 bits has the colours from 16 on.
        std::vector<std::uint32_t> colors(256, 0xFF0000FF);
        std::fill(colors.begin() + 16, colors.begin() + 32, 0xFF00FF00);
        for (const bool apart : {false, true}) {
            Exact r;
            r.pointer(c::cbp, r.store(colors));
            r.cmd(c::cbw, kRam >> 24 << 16);
            r.cmd(c::clut, 3 | 0xFF << 8);
            r.cmd(c::cload, 32);
            const Addr zeros = r.store(std::vector<std::uint32_t>(16 * 16));
            r.texture(zeros, 4, 4, 32, 4);
            r.cmd(c::tbp0 + 1, zeros);
            r.cmd(c::tbw0 + 1, (zeros >> 24 << 16) | 32);
            r.cmd(c::tsize0 + 1, 3 | 3 << 8);
            r.cmd(c::tmode, 1 << 16 | (apart ? 1 << 8 : 0));
            r.cmd(c::tfilter, 4);
            r.textured(kSprites, {{0, 0, kWhite, 0, 0, 0}, {32, 32, kWhite, 16, 16, 0}});
            r.run();
            CHECK(r.rgb(3, 3) == (apart ? 0x00FF00u : 0x0000FFu));
        }
    }
    {
        // DXT5: colours are only moved up, and it has the mode of three colours. The indices 0 to 3 in the first row.
        const auto block = [](std::uint16_t first, std::uint16_t second) {
            Exact r;
            std::array<std::uint8_t, 16> b{0xE4,
                                           0,
                                           0,
                                           0,
                                           std::uint8_t(first),
                                           std::uint8_t(first >> 8),
                                           std::uint8_t(second),
                                           std::uint8_t(second >> 8)};
            b[8] = 0 | 2 << 3 | (7 & 3) << 6;
            b[9] = 7 >> 2;
            b[14] = 200;
            b[15] = 100;  // alphas 0, 2, 7
            r.texture(r.store(b.data(), b.size()), 2, 2, 4, 10);
            r.textured(kSprites, {{0, 0, kWhite, 0, 0, 0}, {4, 4, kWhite, 4, 4, 0}});
            r.run();
            return std::array{r.rgb(0, 0), r.rgb(1, 0), r.rgb(2, 0), r.rgb(3, 0)};
        };
        // Red is at the top of the word: 0xF800 is 248 of it.
        CHECK((block(0xF800, 0x001F) == std::array<std::uint32_t, 4>{0x0000F8, 0xF80000, 0x5200A5, 0xA50052}));
        CHECK((block(0x001F, 0xF800) == std::array<std::uint32_t, 4>{0xF80000, 0x0000F8, 0x7C007C, 0}));
    }
    // Without coordinates a vertex has those of the last that had any, in another list too.
    Exact r;
    ramp(r, 4, false);
    r.textured(kPoints, {{9, 0, kWhite, 0, 0, 0}});
    r.run();
    r.flat(kPoints, {{kWhite, 5, 5, 0}});
    r.run();
    CHECK(r.rgb(5, 5) == 9);
    // A q that is not above 0 gives the last texel.
    Exact behind;
    behind.camera();
    ramp(behind, 4, false);
    behind.cmd(c::tmap, 1);
    behind.cmd(c::tgenn, 0);
    for (int i = 0; i < 12; i++)
        behind.f(c::tgend, i == 11 ? -1.0f : 0.0f);
    behind.draw(kColor | kPosF, kPoints, std::vector<Flat>{{kWhite, 0, 0, 0}});
    behind.run();
    CHECK(behind.rgb(240, 136) == 15);
}

// ---- vertices

const std::vector<Flat> kFront = {{kWhite, -0.5f, 0.5f, 0}, {kWhite, 0.5f, 0.5f, 0}, {kWhite, -0.5f, -0.5f, 0}};

TEST(ge_exact_vertices) {
    // The depth that a corner comes to: from 0 to below 65536, or held there.
    for (const auto& [z, held, there] : {std::tuple{65535.5f, false, 65535},
                                         {65536.0f, false, -1},
                                         {-0.0078125f, false, -1},
                                         {0.0f, false, 0},
                                         {70000.0f, true, 65535},
                                         {-9.0f, true, 0}}) {
        for (const unsigned type : {kTriangles, kSprites}) {
            Exact r;
            r.camera();
            r.f(c::sz, 0);
            r.f(c::tz, z);
            r.cmd(c::cle, held);
            r.cmd(c::zte, 1);
            r.cmd(c::ztest, 1);
            r.draw(kColor | kPosF, type,
                   type == kSprites ? std::vector<Flat>{kFront[0], {kWhite, 0.5f, -0.5f, 0}} : kFront);
            r.run();
            CHECK((r.rgb(180, 90) != 0) == (there >= 0));
            if (there >= 0)
                CHECK(r.deep(180, 90) == there);
        }
    }
    // Past the side of what is seen a triangle is drawn whole, past the engine's space it is not.
    for (const float far : {5.0f, 9.0f}) {
        Exact r;
        r.camera();
        r.draw(kColor | kPosF, kTriangles,
               std::vector<Flat>{{kWhite, -1, 1, 0}, {kWhite, far, 1, 0}, {kWhite, -1, -1, 0}});
        r.run();
        CHECK((r.count(kWhite) > 1000) == (far == 5));
    }
    // Behind the eye: cut off there with one or two corners behind, as the other way does it but for the rounding.
    // Here w is 1 - z and what is seen starts at a z of 0.
    for (const int behind : {0, 1, 2, 3}) {
        int count[2];
        std::vector<std::uint32_t> color[2];
        for (const bool exact : {false, true}) {
            Rig r(2, exact);
            r.camera();
            r.cmd(c::cle, 1);
            r.matrix(c::projn, c::projd, 0, {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 3, -1, 0, 0, -1, 1});
            std::vector<Flat> v{{kRed, -0.5f, 0.4f, 0.2f}, {kGreen, 0.4f, 0.3f, 0.5f}, {kBlue, 0.1f, -0.6f, 0.3f}};
            for (int i = 0; i < behind; i++)
                v[static_cast<std::size_t>(i)].z = -1.5f;
            r.draw(kColor | kPosF, kTriangles, v);
            r.run();
            count[exact] = 480 * 272 - r.count(0);
            for (int y = 0; y < 272; y += 5) {
                for (int x = 0; x < 480; x += 5)
                    color[exact].push_back(r.rgb(x, y));
            }
        }
        CHECK((count[1] > 0) == (behind < 3) && std::abs(count[0] - count[1]) <= 100);
        int off = 0;
        for (std::size_t i = 0; i < color[0].size(); i++) {
            for (const int shift : {0, 8, 16}) {
                off += std::abs(static_cast<int>(color[0][i] >> shift & 0xFF) -
                                static_cast<int>(color[1][i] >> shift & 0xFF)) > 4;
            }
        }
        CHECK(off == 0);
    }
    // Flat shading takes the newest corner's colour, also in a strip.
    Exact strip;
    strip.cmd(c::shade, 0);
    strip.flat(kStrip, {{kRed, 0, 0, 0}, {kRed, 0, 8, 0}, {kGreen, 8, 0, 0}, {kBlue, 8, 8, 0}});
    strip.run();
    CHECK(strip.rgb(1, 1) == 0x00FF00 && strip.rgb(6, 6) == 0xFF0000);
    // Without a position nothing is drawn, and in through mode one of 8 bits is nothing.
    Exact none;
    none.draw(kColor | kThrough, kTriangles, std::vector<std::uint32_t>(3, kWhite));
    none.run();
    CHECK(none.ge->pixels() == 0);
    // A normal of nothing is as long as any other.
    const auto lit = [](const std::vector<Lit>& v, const std::function<void(Rig&)>& set) {
        Exact r;
        r.camera();
        r.cmd(c::lte, 1);
        r.cmd(c::mac, 0x404040);
        r.cmd(c::mdc, 0x808080);
        r.cmd(c::msc, 0xFFFFFF);
        for (unsigned n = 0; n < 4; n++) {
            r.f(c::lka0 + 3 * n, 1);
            r.f(lz(n), 1);
        }
        set(r);
        r.draw(kNormalF | kPosF, kSprites, v);
        r.run();
        return r.rgb(240, 136);
    };
    const auto square = [](float x, float y, float z) {
        return std::vector<Lit>{{x, y, z, -0.5f, 0.5f, 0}, {x, y, z, 0.5f, -0.5f, 0}};
    };
    const auto front = [](Rig& r) {
        r.cmd(c::le0, 1);
        r.cmd(c::lac0 + 1, 0xFFFFFF);
    };
    CHECK(lit(square(0, 0, 1), front) == 0x808080 && lit(square(0, 0, 7), front) == 0x808080);
    CHECK(lit(square(0, 0, 0), front) == 0x4A4A4A);  // to (1, 1, 1), 147 of 256: (257 x 295) >> 10
    // At 45 degrees 181 of 256: (257 x 363) >> 10.
    CHECK(lit(square(0, 0, 1), [&](Rig& r) {
              front(r);
              r.f(c::lx0, 1);
          }) == 0x5B5B5B);
}

// ---- curves

TEST(ge_exact_curves) {
    // The same surface as the other way draws, but for the rounding: its whole square, and a hill of four colours.
    const auto drawn = [](bool exact, unsigned command, unsigned across, unsigned down, unsigned kind,
                          std::uint32_t cut) {
        auto r = std::make_unique<Rig>(2, exact);
        r->camera();
        std::vector<Flat> v;
        for (unsigned y = 0; y < down; y++) {
            for (unsigned x = 0; x < across; x++) {
                v.push_back(
                    {0xFF000000 | 60 * x | 60 * y << 8, -0.5f + static_cast<float>(x) / static_cast<float>(across - 1),
                     0.5f - static_cast<float>(y) / static_cast<float>(down - 1), x % 3 && y % 3 ? 0.4f : 0.0f});
            }
        }
        r->cmd(c::vtype, kColor | kPosF);
        r->pointer(c::vadr, r->store(v));
        r->cmd(c::divide, cut);
        r->cmd(c::ppm, kind);
        r->cmd(command, across | down << 8 | (command == c::spline ? 0xF << 16 : 0));
        r->run();
        return r;
    };
    for (const auto& [command, across, down] :
         {std::tuple<unsigned, unsigned, unsigned>{c::bezier, 4, 4}, {c::spline, 5, 4}, {c::spline, 4, 4}}) {
        const auto plain = drawn(false, command, across, down, 0, 6 | 8 << 8);
        const auto exact = drawn(true, command, across, down, 0, 6 | 8 << 8);
        int off = 0;
        int missing = 0;
        for (int y = 0; y < 272; y++) {
            for (int x = 0; x < 480; x++) {
                const std::uint32_t a = plain->rgb(x, y);
                const std::uint32_t b = exact->rgb(x, y);
                missing += (plain->at(x, y) >> 24 | a) != 0 && b == 0 && a > 0x000202;
                for (const int shift : {0, 8, 16})
                    off += std::abs(static_cast<int>(a >> shift & 0xFF) - static_cast<int>(b >> shift & 0xFF)) > 4;
            }
        }
        CHECK(missing < 700 && off < 900);
    }
    // A step is 256 / n of the way, rounded down to the middle and up after it: a third is 85 and two thirds 171.
    Exact r;
    r.camera();
    r.cmd(c::vtype, kColor | kPosF);
    std::vector<Flat> v;
    for (int y = 0; y < 4; y++) {
        for (int x = 0; x < 4; x++)
            v.push_back({kWhite, -0.5f + static_cast<float>(x) / 3, 0.5f - static_cast<float>(y) / 3, 0});
    }
    r.pointer(c::vadr, r.store(v));
    r.cmd(c::divide, 3 | 1 << 8);
    r.cmd(c::ppm, 2);
    r.cmd(c::bezier, 4 | 4 << 8);
    r.run();
    std::set<int> columns;
    for (int x = 0; x < 480; x++) {
        for (int y = 0; y < 272; y++) {
            if (r.rgb(x, y))
                columns.insert(x);
        }
    }
    // 120, 360 and between them 240 x 85 / 256 = 79.7 and 160.3 further.
    CHECK((columns == std::set<int>{120, 199, 280, 360}));
}

// ---- memory

TEST(ge_exact_copies) {
    // A row onto itself, 4 bytes further: four blocks of 16 bytes are read at a time, and the fifth is read from what
    // is still waiting to be written at its place, which has what was there for the first.
    const auto copied = [](bool exact, unsigned from, unsigned to, unsigned count) {
        Rig r(2, exact);
        std::uint8_t* const bytes = r.vram->bytes().data() + 0x40000;
        for (unsigned i = 0; i < 1024; i++)
            bytes[i] = static_cast<std::uint8_t>(i % 251);
        r.cmd(c::xbp1, 0x40000);
        r.cmd(c::xbw1, kVram >> 24 << 16 | 512);
        r.cmd(c::xbp2, 0x40000);
        r.cmd(c::xbw2, kVram >> 24 << 16 | 512);
        r.cmd(c::xpos1, from);
        r.cmd(c::xpos2, to);
        r.cmd(c::xsize, count - 1);
        r.cmd(c::xstart, 1);
        r.run();
        return Bytes(bytes, bytes + 1024);
    };
    const auto value = [](unsigned i) { return static_cast<std::uint8_t>(i % 251); };
    const Bytes on = copied(true, 0, 1, 32);
    const Bytes plain = copied(false, 0, 1, 32);
    for (unsigned i = 0; i < 1024; i++) {
        const bool inside = i >= 4 && i < 132;
        CHECK(plain[i] == value(inside ? i - 4 : i));
        CHECK(on[i] == value(!inside ? i : i >= 68 && i < 72 ? i - 8 : i >= 72 && i < 84 ? i - 72 : i - 4));
    }
    // Far enough apart, or back, it is a copy like any other.
    CHECK(copied(true, 0, 40, 32) == copied(false, 0, 40, 32) && copied(true, 9, 1, 60) == copied(false, 9, 1, 60));
}

// ---- a Vita's own pictures

// What the pictures of 256 by 256 that a program drew on a Vita (on the MIPS, 2026-12-31) come to: each row is a light
// or a colour that comes, each column a texel or a colour that is there. The number in front says what was drawn.
struct Measured {
    unsigned what;
    std::uint32_t sum;
};
constexpr Measured kOnAVita[] = {
    {0x1000, 0xAEA7C69D}, {0x1001, 0xAEA7C69D}, {0x1010, 0x4CFEDFBE}, {0x1011, 0x4CFEDFBE}, {0x1100, 0x3EC39DC5},
    {0x1101, 0x3BC9E72F}, {0x1110, 0xE7F11DC5}, {0x1111, 0xCF450A13}, {0x1200, 0x59BE900D}, {0x1201, 0x59BE900D},
    {0x1210, 0x2570C104}, {0x1211, 0x2570C104}, {0x1300, 0x3EC39DC5}, {0x1301, 0x3EC39DC5}, {0x1310, 0xE7F11DC5},
    {0x1311, 0xE7F11DC5}, {0x1400, 0xD6859B45}, {0x1401, 0xD6859B45}, {0x1410, 0xE59B54C5}, {0x1411, 0xE59B54C5},
    {0x2000, 0xA7A50265}, {0x2001, 0x39219319}, {0x2010, 0x7248CA85}, {0x2011, 0x4E79D221}, {0x3000, 0xD6859B45},
    {0x3001, 0x41E75F28}, {0x3002, 0xFBD3D945}, {0x3003, 0x90885A05}, {0x3004, 0xF8CB02C5}, {0x3005, 0x324F10C5},
    {0x3100, 0xF529EC45}, {0x3101, 0x5BA2E505}, {0x3102, 0x4228ED05}, {0x3103, 0x0500F845}, {0x3104, 0x404F90C5},
    {0x3105, 0x7128BD05}, {0x3200, 0x213F5845}, {0x3201, 0xAAC8D485}, {0x3202, 0xC41AD885}, {0x3203, 0x44D567C5},
    {0x3204, 0x02CA40A5}, {0x3205, 0xA1530E85}, {0x4000, 0xD89A44D7}, {0x4100, 0x9E1013C7}, {0x4200, 0x3E40517D},
    {0x4300, 0xFCA6F1C5}, {0x4400, 0x1DB35CC5}, {0x4500, 0x76AF20C5}, {0x5000, 0x396ABDFD}, {0x5001, 0x396ABDFD},
    {0x5010, 0xC978A51D}, {0x5011, 0xC978A51D}, {0x5020, 0x18278B25}, {0x5021, 0x18278B25}, {0x5030, 0x4CD8617F},
    {0x5031, 0x4CD8617F},
};

std::uint32_t drawn_as_on_the_vita(bool exact, unsigned what) {
    Rig r(2, exact);
    const unsigned part = what >> 12;
    const bool five_in = part == 2;
    const bool five_out = five_in && (what & 1);
    std::vector<std::uint32_t> ramp(256 * 8);
    std::vector<std::uint16_t> small(64 * 8);
    for (unsigned k = 0; k < ramp.size(); k++) {
        const unsigned a = k & 255;
        ramp[k] = a | (255 - a) << 8 | (a ^ 0x55) << 16 | a << 24;
    }
    for (unsigned k = 0; k < small.size(); k++) {
        const unsigned a = k & 31;
        small[k] = static_cast<std::uint16_t>(a | (31 - a) << 5 | (a ^ 10) << 10 | (k & 32) << 10);
    }
    r.cmd(c::fpf, five_out ? 1 : 3);
    r.cmd(c::shade, 0);
    if (five_in) {
        r.texture(r.store(small), 6, 3, 64, 1);
    } else {
        r.texture(r.store(ramp), 8, 3, 256);
    }
    const auto rows = [&](float width, bool white) {
        std::vector<Textured> v;
        for (unsigned n = 0; n < 256; n++) {
            const std::uint32_t color = white ? kWhite : n * 0x01010101u;
            const auto y = static_cast<float>(n);
            v.push_back({0, 0, color, 0, y, 0});
            v.push_back({width, 1, color, width, y + 1, 0});
        }
        r.textured(kSprites, v);
    };
    if (part <= 2) {
        const unsigned doubled = what >> 4 & 1;
        r.cmd(c::tfunc, five_in ? 1 << 8 | doubled << 16 : (what >> 8 & 15) | (what & 1) << 8 | doubled << 16);
        r.cmd(c::tec, 0xE08020);
        rows(five_in ? 64.0f : 256.0f, false);
    } else if (part == 5) {  // a row for each amount of fog, from the distance as the PlayStation's emulator has it
        constexpr std::uint32_t kFog[] = {0, 0xFFFFFF, 0xE08020, 0x7F8001};
        r.camera();
        r.f(c::sx, 128);
        r.f(c::sy, 128);
        r.cmd(c::offsetx, (2048 - 128) * 16);
        r.cmd(c::offsety, (2048 - 128) * 16);
        r.matrix(c::projn, c::projd, 0, {1 / 128.f, 0, 0, 0, 0, 1 / 128.f, 0, 0, 0, 0, 0, 0, -1, -1, 0, 1});
        r.cmd(c::tfunc, what & 1 ? 1 << 8 | 1 << 16 : 3 | 1 << 8);
        r.cmd(c::fge, 1);
        r.cmd(c::fog1, 0xC37F00);
        r.cmd(c::fog2, 0xBB8081);
        r.cmd(c::fc, kFog[what >> 4 & 3]);
        std::vector<Textured> v;
        for (unsigned n = 0; n < 256; n++) {
            const auto y = static_cast<float>(n);
            v.push_back({0, 0, 0x7F7F7F7F, 0, y, y});
            v.push_back({1, 0.125f, 0x7F7F7F7F, 256, y + 1, y});
        }
        r.draw(kTexF | kColor | kPosF, kSprites, v);
    } else {
        constexpr std::uint32_t kFixed[][2] = {{0xFFFFFF, 0xFFFFFF}, {0x808080, 0x808080}, {0x7F7F7F, 0x7F7F7F},
                                               {0x404040, 0xFFFFFF}, {0x3F3F3F, 0xFFFFFF}, {0xFFFFFF, 0x808080}};
        rows(256, true);
        r.cmd(c::tme, 0);
        r.cmd(c::abe, 1);
        r.cmd(c::blend, (part == 3 ? 10 | 10 << 4 : 2 | 3 << 4) | (what >> 8 & 15) << 8);
        r.cmd(c::fixa, kFixed[what & 15][0]);
        r.cmd(c::fixb, kFixed[what & 15][1]);
        rows(256, false);
    }
    r.run();
    std::uint32_t sum = 0x811C9DC5;
    for (int y = 0; y < 256; y++) {
        for (int x = 0; x < 256; x++) {
            const std::uint32_t v =
                five_out ? r.at16(static_cast<std::uint32_t>(y * 512 + x) * 2) & 0x7FFFu : r.rgb(x, y);
            sum = (sum ^ v) * 0x01000193;
        }
    }
    return sum;
}

TEST(ge_as_on_a_vita) {
    for (const Measured& m : kOnAVita) {
        CHECK(drawn_as_on_the_vita(false, m.what) == m.sum);
        CHECK(drawn_as_on_the_vita(true, m.what) == m.sum);
    }
}

// Rows of up to 2,040 pixels, as a Vita has them.
TEST(ge_copies_wide_rows) {
    for (const bool exact : {false, true}) {
        for (const unsigned stride : {0x3F8u, 0x400u, 0x408u, 0x500u, 0x7F8u}) {
            for (const bool to_wide : {false, true}) {
                Rig r(2, exact);
                std::vector<std::uint16_t> source(0x800 * 4);
                for (unsigned i = 0; i < source.size(); i++)
                    source[i] = static_cast<std::uint16_t>(i + 1);
                const Addr from = r.store(source);
                r.cmd(c::xbp1, from);
                r.cmd(c::xbw1, from >> 24 << 16 | (to_wide ? 64 : stride));
                r.cmd(c::xbp2, 0);
                r.cmd(c::xbw2, kVram >> 24 << 16 | (to_wide ? stride : 64));
                r.cmd(c::xpos1, 0);
                r.cmd(c::xpos2, 0);
                r.cmd(c::xsize, 7 | 3 << 10);
                r.cmd(c::xstart, 0);
                r.run();
                for (unsigned y = 0; y < 4; y++) {
                    for (unsigned x = 0; x < 8; x++)
                        CHECK(r.at16((y * (to_wide ? stride : 64) + x) * 2) == source[y * (to_wide ? 64 : stride) + x]);
                }
            }
        }
    }
}

TEST(ge_exact_depth_order) {
    // The depth buffer is stored in an order of its own, which two mirrors of the video RAM undo: one for a picture of
    // 16 bits, one for 32. The driver chooses it by the width.
    for (const std::uint32_t order : {0u, 0x200u, 0x400u, 0x1000u}) {
        for (const bool wide : {false, true}) {
            Exact r;
            r.ge->edram_control()->write(0x70, 4, order ? 0 : 1);
            if (order)
                r.ge->edram_control()->write(0x80, 4, order >> 1);
            r.cmd(c::fpf, wide ? 3 : 0);
            r.cmd(c::zte, 1);
            r.cmd(c::ztest, 1);
            r.flat(kTriangles, {{kWhite, 0, 0, 0}, {kWhite, 512, 0, 51200}, {kWhite, 0, 512, 0}});
            // Copied out through its mirror, by the engine itself.
            const Addr mirror = kVram + (wide ? 0x600000 : 0x200000) + kDepth;
            r.cmd(c::xbp1, mirror);
            r.cmd(c::xbw1, mirror >> 24 << 16 | 512);
            r.cmd(c::xbp2, kData);
            r.cmd(c::xbw2, kData >> 24 << 16 | 512);
            r.cmd(c::xpos1, 0);
            r.cmd(c::xpos2, 0);
            r.cmd(c::xsize, 199 | 63 << 10);
            r.cmd(c::xstart, 0);
            r.data = kData + 0x100000;
            r.run();
            int linear = 0;
            int raw = 0;
            for (unsigned y = 0; y < 64; y++) {
                for (unsigned x = 0; x < 200; x++) {
                    std::uint16_t z;
                    std::memcpy(&z, r.ram->bytes().data() + (kData - kRam) + (y * 512 + x) * 2, 2);
                    const int expected = static_cast<int>(x) * 100 + 50;
                    linear += std::abs(z - expected) <= 2;
                    raw += std::abs(r.at16(kDepth + (y * 512 + x) * 2) - expected) <= 2;
                }
            }
            CHECK(linear == 64 * 200 && raw <= 64 * 200 / 2);
        }
    }
    // Region 1 is taken off where a pixel goes: across by fours, and an odd one turns each four round.
    for (const unsigned left : {4u, 5u, 6u}) {
        Exact r;
        r.cmd(c::fbp, 512 * 4 * 16);
        r.cmd(c::region1, left | 2 << 10);
        r.cmd(c::region2, 20 | 10 << 10);
        r.rect(0, 0, 8, 272, kRed);
        r.rect(8, 0, 480, 272, kBlue);
        r.run();
        const std::string top = r.shown(20, 26);
        const auto row = [&](int y) { return top.substr(static_cast<std::size_t>(y) * 21, 20); };
        CHECK(row(15) == std::string(20, '.') && row(25) == std::string(20, '.'));
        const auto before = [&](int x) { return r.rgb(512 + x, 15); };  // the end of the row above
        if (left == 4) {
            CHECK(row(16) == "rrrrbbbbbbbbbbbbb..." && row(24) == row(16) && before(-1) == 0);
        } else if (left == 6) {
            CHECK(row(16) == "bbbbbbbbbbbbb......." && before(-1) == 0x0000FF && before(-2) == 0x0000FF &&
                  before(-3) == 0);
        } else {
            CHECK(row(16) == "bbbbbbbbbbbb...b...." && before(-1) == 0 && before(-2) == 0x0000FF &&
                  before(-4) == 0x0000FF);
        }
    }
    Exact none;
    none.cmd(c::region1, 9);
    none.cmd(c::region2, 4 | 271 << 10);
    none.rect(0, 0, 480, 272, kWhite);
    none.run();
    CHECK(none.count(kWhite) == 0);
}

// What stops the other way of drawing and is known here; a third CALL inside two is passed over.
TEST(ge_exact_lists) {
    unsigned stopped = 0;
    for (unsigned n = 0; n < 256; n++) {
        if (n == c::end || n == c::jump || n == c::call || n == c::bjump || n == c::ret)
            continue;
        stopped += !stop_of([&](Rig& r) { r.cmd(n, 0); }, true).empty();
    }
    // The numbers that no command has, a copy from address 0, and immediate drawing.
    CHECK(stopped == 17 + 5 + 1 + 1);
    Exact r;
    const Addr start = kList;
    const auto at = [&](std::size_t index) { return start + static_cast<Addr>(index * 4); };
    const std::size_t first = r.list.size();
    r.cmd(c::base, 0x080000);       // 0
    r.cmd(c::call, at(first + 4));  // 1
    r.cmd(c::finish);
    r.cmd(c::end);                  // 2, 3
    r.cmd(c::call, at(first + 6));  // 4
    r.cmd(c::ret);                  // 5
    r.cmd(c::call, at(first + 9));  // 6: nowhere to go back from
    r.rect(0, 0, 1, 1, kRed);       // so this is drawn
    r.cmd(c::ret);
    r.run();
    CHECK(r.rgb(0, 0) == 0x0000FF);
}

// The same bytes with any number of workers, whatever is drawn.
TEST(ge_exact_workers) {
    Bytes first;
    for (const unsigned workers : {1u, 8u, 3u}) {
        Exact r(workers);
        std::mt19937 random(11);
        const auto place = [&](unsigned most) { return static_cast<float>(random() % (most * 16)) / 16 - 20; };
        std::vector<std::uint32_t> texels(64 * 64);
        for (std::uint32_t& t : texels)
            t = static_cast<std::uint32_t>(random());
        const Addr image = r.store(texels);
        r.clear(0x20304050);
        for (int n = 0; n < 60; n++) {
            r.texture(image, 6, 6, 64);
            r.cmd(c::tme, random() % 2);
            r.cmd(c::tfilter, random() % 2 ? 0x101 : 0);
            r.cmd(c::tfunc, random() % 5);
            r.cmd(c::abe, random() % 2);
            r.cmd(c::blend, random() % 10 | random() % 10 << 4 | random() % 6 << 8);
            r.cmd(c::zte, random() % 2);
            r.cmd(c::ztest, 1 + random() % 7);
            r.cmd(c::dte, random() % 2);
            r.cmd(c::dith1, random() & 0xFFFF);
            r.cmd(c::shade, random() % 2);
            std::vector<Textured> v;
            v.reserve(12);
            for (int i = 0; i < 12; i++) {
                v.push_back({place(100), place(100), static_cast<std::uint32_t>(random()), place(520), place(300),
                             static_cast<float>(random() % 65536)});
            }
            r.textured(static_cast<unsigned>(random() % 7), v);
        }
        r.run();
        const ByteSpan bytes = r.vram->bytes();
        if (first.empty())
            first.assign(bytes.begin(), bytes.end());
        CHECK(r.ge->pixels() > 500000 && std::equal(bytes.begin(), bytes.end(), first.begin()));
    }
}

}  // namespace

}  // namespace vitaemu
