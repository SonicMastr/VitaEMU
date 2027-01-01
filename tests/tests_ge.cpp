// Tests of the graphics engine (stage 4 of the PSP side): lists and registers, then small pictures
// whose pixels are worked out by hand.
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <random>
#include <vector>

#include "ge_rig.h"

namespace vitaemu {

using namespace ge_test;

namespace {

TEST(ge_lists) {
    Rig rig;
    Ge& ge = *rig.ge;
    bool line = false;
    int alarms = 0;
    ge.on_interrupt = [&](bool level) { line = level; };
    ge.on_alarm_set = [&] { alarms++; };
    rig.run();  // what setup() put in the list
    ge.write(0x310, 4, 0xF);

    // A list that jumps, calls two deep, and returns; each place leaves its mark in a matrix.
    const auto mark = [&](unsigned value) { rig.f(c::worldd, static_cast<float>(value)); };
    const auto at = [&](std::size_t index) { return kList + static_cast<Addr>(index * 4); };
    rig.cmd(c::worldn, 0);       // 0
    rig.cmd(c::base, 0x080000);  // 1
    rig.cmd(c::jump, at(4));     // 2
    mark(99);                    // 3: jumped over
    rig.cmd(c::call, at(8));     // 4
    mark(4);                     // 5
    rig.cmd(c::finish);          // 6
    rig.cmd(c::end);             // 7
    mark(1);                     // 8
    rig.cmd(c::call, at(12));    // 9
    mark(3);                     // 10
    rig.cmd(c::ret);             // 11
    mark(2);                     // 12
    rig.cmd(c::ret);             // 13
    ge.write(0x308, 4, 7);
    rig.start();
    // The work takes time: it still runs, and nothing is raised yet.
    CHECK(ge.read(0x100, 4) == 1 && ge.read(0x304, 4) == 0 && !line && alarms >= 1);
    rig.wait();
    CHECK(rig.scheduler.now() > 0);
    CHECK(ge.read(0x100, 4) == 0 && ge.read(0x304, 4) == 6 && line);  // FINISH and END
    for (unsigned n = 0; n < 4; n++)
        CHECK(ge.read(0xD80 + 4 * n, 4) == std::bit_cast<std::uint32_t>(static_cast<float>(n + 1)) >> 8);
    CHECK(ge.read(0x108, 4) == at(8));  // past the END
    CHECK(ge.read(0x110, 4) == at(5) && ge.read(0x114, 4) == at(10));
    CHECK(ge.read(0x800 + 4 * c::jump, 4) == (c::jump << 24 | (at(4) & 0xFFFFFF)));
    CHECK(ge.read(0x800 + 4 * c::iadr, 4) == c::iadr << 24);  // never given: the command with nothing
    ge.write(0x30C, 4, 4);
    CHECK(line);  // END still
    ge.write(0x310, 4, 2);
    CHECK(!line && ge.read(0x304, 4) == 4 && ge.read(0x308, 4) == 3);
    ge.write(0x310, 4, 4);

    // A stall address: it waits there, and goes on as the address is moved. SIGNAL then END stops.
    rig.list = {c::worldn << 24, c::signal << 24 | 0x20000, c::end << 24, c::finish << 24, c::end << 24};
    rig.start(at(1));
    rig.wait();
    CHECK(ge.read(0x100, 4) == 1 && ge.read(0x108, 4) == at(1) && ge.read(0x304, 4) == 0);
    ge.write(0x10C, 4, at(5));
    rig.wait();
    CHECK(ge.read(0x100, 4) == 0 && ge.read(0x304, 4) == 3 && ge.read(0x108, 4) == at(3));
    ge.write(0x310, 4, 3);
    ge.write(0x100, 4, 1);  // on from where it stopped
    rig.wait();
    CHECK(ge.read(0x304, 4) == 6);

    // ORIGIN and OFFSET move what addresses are counted from; RET puts the caller's back.
    rig.list = {c::offset << 24 | (kList >> 8),
                c::base << 24,
                c::call << 24 | 0x20,
                c::finish << 24,
                c::end << 24,
                0,
                0,
                0,
                c::origin << 24,
                c::ret << 24};
    ge.write(0x120, 4, 0);
    rig.start();
    rig.wait();
    CHECK(ge.read(0x108, 4) == at(5) && ge.read(0x120, 4) == kList && ge.read(0x124, 4) == kList);

    // The video RAM's size and control, and the reset.
    CHECK(ge.read(0x008, 4) == 2048 && ge.read(0x000, 4) == 0 && ge.read(0x004, 4) == 0);
    ge.write(0x400, 4, 2);
    ge.write(0x200, 4, 1);
    CHECK(ge.read(0x400, 4) == 2 && ge.read(0x200, 4) == 1);
    const std::shared_ptr<Device> edram = ge.edram_control();
    edram->write(0x80, 4, 0x200);
    edram->write(0x10, 4, 1);
    CHECK(edram->read(0x80, 4) == 0x200 && edram->read(0x10, 4) == 0);
    CHECK(throws<UnmappedOffset>([&] { edram->read(0x14, 4); }));
    ge.write(0x000, 4, 1);
    CHECK(ge.read(0x800 + 4 * c::offset, 4) >> 24 == c::offset && ge.read(0x100, 4) == 0);  // the values stay
    for (Addr offset : {0x00C, 0x12C, 0x300, 0x30C, 0x310, 0x500, 0xE50})
        CHECK(throws<UnmappedOffset>([&] { ge.read(offset, 4); }));
    for (Addr offset : {0x008, 0x304, 0x800, 0xC00})
        CHECK(throws<UnmappedOffset>([&] { ge.write(offset, 4, 1); }));
    CHECK(throws<UnmappedOffset>([&] { ge.read(0x100, 2); }));

    // While it runs only the run bit and the stall address are written; 0 stops it.
    rig.list = {0, 0};
    rig.start(at(1));
    CHECK(throws<GeUnknown>([&] { ge.write(0x108, 4, kList); }));
    ge.write(0x100, 4, 0);
    CHECK(ge.read(0x100, 4) == 0 && rig.scheduler.until_next_event() == UINT64_MAX);
}

TEST(ge_branches) {
    // BBOX says whether a box could be seen; BJUMP jumps when it could not.
    for (const bool through : {false, true}) {
        for (const float x : {0.0f, 5000.0f}) {
            Rig rig;
            rig.camera();
            const float cx = through ? 100 + x : x;
            const float size = through ? 50.0f : 0.5f;
            std::vector<Flat> box;
            box.reserve(8);
            for (int n = 0; n < 8; n++) {
                box.push_back(
                    {0, cx + (n & 1 ? size : 0), (through ? 100.0f : 0.0f) + (n & 2 ? size : 0), n & 4 ? size : 0});
            }
            rig.cmd(c::vtype, kColor | kPosF | (through ? kThrough : 0));
            rig.pointer(c::vadr, rig.store(box));
            rig.cmd(c::bbox, 8);
            const std::size_t jump = rig.list.size() + 1;
            rig.cmd(c::base, 0x080000);
            rig.cmd(c::bjump, 0);
            rig.rect(0, 0, 1, 1, kWhite);
            rig.list[jump] |= (kList + static_cast<Addr>(rig.list.size() * 4)) & 0xFFFFFF;
            rig.run();
            CHECK((rig.rgb(0, 0) == 0xFFFFFF) == (x == 0));
        }
    }
    CHECK(stop_of([](Rig& r) { r.cmd(c::ret); }).find("RET") != std::string::npos);
    CHECK(stop_of([](Rig& r) {
              r.cmd(c::base, 0x080000);
              r.cmd(c::call, kList + static_cast<Addr>(r.list.size() * 4));  // calls itself
          }).find("third CALL") != std::string::npos);
    CHECK(stop_of([](Rig& r) {
              r.cmd(c::base, 0x080000);
              r.cmd(c::jump, kList + static_cast<Addr>(r.list.size() * 4));  // never ends
          }).find("does not end") != std::string::npos);
}

TEST(ge_commands) {
    // Every command number either does something or stops with its name.
    unsigned stopped = 0;
    for (unsigned n = 0; n < 256; n++) {
        if (n == c::end || n == c::jump || n == c::call || n == c::bjump || n == c::ret)
            continue;
        stopped += !stop_of([&](Rig& r) { r.cmd(n, 0); }).empty();
    }
    // The numbers no command has; then, with a value of nothing: the two curves (cut into 0), a
    // copy from address 0, and immediate drawing.
    CHECK(stopped == 17 + 5 + 2 + 1 + 1);
    CHECK(stop_of([](Rig& r) { r.cmd(0xFF, 0x123456); }).empty());  // known, and does nothing
    CHECK(stop_of([](Rig& r) { r.cmd(0x29); }).find("command 0x29") != std::string::npos);
    CHECK(stop_of([](Rig& r) { r.cmd(c::ap2); }).find("AP2") != std::string::npos);
    CHECK(stop_of([](Rig& r) {
              r.cmd(c::worldn, 12);
              r.cmd(c::worldd);
          }).find("matrix") != std::string::npos);

    // Values that are not known.
    const std::vector<Flat> one = {{kWhite, 0, 0, 0}, {kWhite, 8, 8, 0}};
    const auto with = [&](unsigned command, std::uint32_t arg) {
        return stop_of([&](Rig& r) {
            r.cmd(command, arg);
            r.flat(kSprites, one);
        });
    };
    CHECK(!with(c::fpf, 4).empty() && !with(c::aae, 1).empty() && !with(c::fbw, 0).empty());
    CHECK(!with(c::fbp, 0x200000).empty() && !with(c::fbw, 0x080200).empty());
    CHECK(!stop_of([&](Rig& r) {
               r.cmd(c::ste, 1);
               r.cmd(c::sop, 6);
               r.flat(kSprites, one);
           }).empty());
    CHECK(!stop_of([&](Rig& r) {
               r.cmd(c::abe, 1);
               r.cmd(c::blend, 11);
               r.flat(kSprites, one);
           }).empty());
    CHECK(!stop_of([&](Rig& r) { r.flat(7, one); }).empty());  // goes on with the one before
    CHECK(!stop_of([&](Rig& r) { r.draw(kPosF | 2u << 2 | kThrough, kSprites, one); }).empty());
    CHECK(!stop_of([&](Rig& r) { r.draw(kColor | kThrough, kSprites, one); }).empty());  // no position
    CHECK(!stop_of([&](Rig& r) { r.draw(kPosF | 3u << 11 | kThrough, kSprites, one); }).empty());
    // Addresses with no memory behind them.
    CHECK(stop_of([](Rig& r) {
              r.cmd(c::base, 0x0A0000);
              r.cmd(c::vadr, 0);
              r.cmd(c::vtype, kPosF);
              r.cmd(c::prim, 1);
          }).find("no memory") != std::string::npos);
}

TEST(ge_shapes) {
    Rig rig;
    rig.clear(0);
    // A rectangle covers the pixels whose centres are inside it.
    rig.rect(1, 1, 4, 3, kWhite);
    rig.rect(5.4f, 0, 7.6f, 1, kRed);  // centres 5.5, 6.5 and 7.5
    // Two triangles that share a side fill a square once: the side's pixels are the lower one's,
    // though the upper one is drawn after it.
    rig.flat(kTriangles, {{kBlue, 4, 4, 0},
                          {kBlue, 4, 8, 0},
                          {kBlue, 0, 8, 0},
                          {kGreen, 0, 4, 0},
                          {kGreen, 4, 4, 0},
                          {kGreen, 0, 8, 0}});
    rig.flat(kPoints, {{kWhite, 6.5f, 5.5f, 0}});
    rig.flat(kLines, {{kWhite, 5, 7, 0}, {kWhite, 8, 7, 0}});  // the far end is left out
    rig.run();
    CHECK(rig.shown(8, 8) ==
          ".....rrr\n"
          ".###....\n"
          ".###....\n"
          "........\n"
          "gggb....\n"
          "ggbb..#.\n"
          "gbbb....\n"
          "bbbb.###\n");

    // A strip and a fan of the same square; a strip of lines.
    for (const unsigned type : {kStrip, kFan}) {
        rig.clear(0);
        const Flat a{kWhite, 0, 0, 0};
        const Flat b{kWhite, 4, 0, 0};
        const Flat d{kWhite, 0, 4, 0};
        const Flat e{kWhite, 4, 4, 0};
        rig.flat(type, type == kStrip ? std::vector<Flat>{a, b, d, e} : std::vector<Flat>{a, b, e, d});
        rig.run();
        CHECK(rig.count(kWhite) == 16);
    }
    rig.clear(0);
    rig.flat(kLineStrip, {{kWhite, 0, 0, 0}, {kWhite, 4, 0, 0}, {kWhite, 4, 4, 0}});
    rig.run();
    CHECK(rig.shown(5, 5) == "#####\n....#\n....#\n....#\n.....\n" && rig.count(kWhite) == 8);

    // Scissor and region both bound what is drawn.
    rig.clear(0);
    rig.cmd(c::scissor1, 2 | 1 << 10);
    rig.cmd(c::scissor2, 9 | 9 << 10);
    rig.cmd(c::region2, 4 | 2 << 10);
    rig.rect(0, 0, 480, 272, kWhite);
    rig.run();
    CHECK(rig.count(kWhite) == 3 * 2 && rig.rgb(2, 1) == 0xFFFFFF && rig.rgb(4, 2) == 0xFFFFFF);

    // Colour across a triangle: a third of each corner in the middle.
    rig.setup();
    rig.clear(0);
    rig.flat(kTriangles, {{kRed, 0.5f, 0.5f, 0}, {kGreen, 30.5f, 0.5f, 0}, {kBlue, 0.5f, 30.5f, 0}});
    rig.run();
    CHECK(rig.rgb(10, 10) == 0x555555);
    CHECK(rig.rgb(0, 0) == 0x0000FF);
    // Flat shading takes the last corner's.
    rig.cmd(c::shade, 0);
    rig.flat(kTriangles, {{kRed, 0, 0, 0}, {kGreen, 30, 0, 0}, {kBlue, 0, 30, 0}});
    rig.run();
    CHECK(rig.rgb(10, 10) == 0xFF0000 && rig.rgb(1, 1) == 0xFF0000);
}

TEST(ge_depth_and_formats) {
    Rig rig;
    // Depth: a pixel passes by the function chosen, and is written if the mask lets it.
    rig.clear(0, 7, 0);
    rig.cmd(c::zte, 1);
    rig.cmd(c::ztest, 7);  // greater or equal: the nearer has the larger z
    rig.rect(0, 0, 4, 4, kRed, 1000);
    rig.rect(2, 0, 6, 4, kGreen, 500);
    rig.rect(4, 0, 8, 4, kBlue, 2000);
    rig.run();
    CHECK(rig.rgb(3, 1) == 0x0000FF && rig.rgb(5, 1) == 0xFF0000 && rig.depth(3, 1) == 1000 && rig.depth(5, 1) == 2000);
    rig.cmd(c::zmsk, 1);
    rig.rect(0, 0, 1, 1, kWhite, 3000);
    rig.cmd(c::zmsk, 0);
    // The range MINZ to MAXZ is for what a matrix has placed: in through mode it is not looked at.
    rig.cmd(c::zte, 0);
    rig.cmd(c::minz, 10);
    rig.cmd(c::maxz, 20);
    rig.rect(8, 0, 9, 1, kWhite, 5);
    rig.rect(9, 0, 10, 1, kWhite, 15);
    rig.rect(10, 0, 11, 1, kWhite, 25);
    rig.run();
    CHECK(rig.rgb(0, 0) == 0xFFFFFF && rig.depth(0, 0) == 1000);
    CHECK(rig.rgb(8, 0) == 0xFFFFFF && rig.rgb(9, 0) == 0xFFFFFF && rig.rgb(10, 0) == 0xFFFFFF);
    for (const bool exact : {false, true}) {
        for (const float z : {5.0f, 15.0f, 25.0f}) {
            Rig placed(2, exact);
            placed.camera();
            placed.f(c::sz, 1);
            placed.f(c::tz, z);
            placed.cmd(c::minz, 10);
            placed.cmd(c::maxz, 20);
            placed.draw(
                kColor | kPosF, kTriangles,
                std::vector<Flat>{{kWhite, -0.5f, 0.5f, 0}, {kWhite, 0.5f, 0.5f, 0}, {kWhite, -0.5f, -0.5f, 0}});
            placed.run();
            CHECK((placed.count(kWhite) > 0) == (z == 15));
        }
    }
    // Without the depth test nothing is written to the depth buffer.
    CHECK(rig.depth(9, 0) == 0);

    // The 16-bit frames.
    const std::uint32_t color = 0x80604020;  // a b g r
    const std::uint16_t expect[3] = {
        static_cast<std::uint16_t>(0x20 >> 3 | (0x40 >> 2) << 5 | (0x60 >> 3) << 11),
        static_cast<std::uint16_t>(0x20 >> 3 | (0x40 >> 3) << 5 | (0x60 >> 3) << 10 | 1 << 15),
        static_cast<std::uint16_t>(0x2 | 0x4 << 4 | 0x6 << 8 | 0x8 << 12)};
    for (unsigned format = 0; format < 3; format++) {
        Rig r;
        r.cmd(c::fpf, format);
        r.cmd(c::cmode, 1 | 7 << 8);
        r.rect(0, 0, 4, 1, color, 0x1234);
        r.cmd(c::cmode, 0);
        r.run();
        CHECK(r.at16(0) == expect[format] && r.at16(3 * 2) == expect[format] && r.at16(4 * 2) == 0);
        CHECK(r.depth(3, 0) == 0x1234);
    }
    // Clearing may leave colour, stencil or depth alone.
    for (unsigned bits = 1; bits <= 4; bits *= 2) {
        Rig r;
        r.cmd(c::cmode, 1 | bits << 8);
        r.rect(0, 0, 1, 1, color, 99);
        r.run();
        CHECK(r.at(0, 0) == (bits == 1   ? 0x00604020u
                             : bits == 2 ? 0x80000000u
                                         : 0u) &&
              r.depth(0, 0) == (bits == 4 ? 99 : 0));
    }
}

TEST(ge_vertex_formats) {
    // Positions of 8 and 16 bits are fractions; colours of 16 bits; indices of 8 and 16.
    const auto where = [](Rig& r) { return r.count(kRed); };
    {
        Rig rig;  // s8 position, 565 colour: each part on its own size, the vertex on the largest
        rig.camera();
        struct V {
            std::uint16_t color;
            std::int8_t x, y, z, pad;
        };
        static_assert(sizeof(V) == 6);
        rig.draw(kPosS8 | 4u << 2, kSprites, std::vector<V>{{0x001F, -64, 64, 0, 0}, {0x001F, 64, -64, 0, 0}});
        rig.run();
        CHECK(where(rig) == 240 * 136 && rig.rgb(120, 68) == 0x0000FF);
    }
    {
        Rig rig;  // s16 position, 4444 colour, 8-bit indices
        rig.camera();
        struct V {
            std::uint16_t color;
            std::int16_t x, y, z;
        };
        const Addr vertices =
            rig.store(std::vector<V>{{0, 0, 0, 0}, {0xF00F, -16384, 16384, 0}, {0xF00F, 16384, -16384, 0}});
        rig.cmd(c::vtype, kPosS16 | 6u << 2 | 1u << 11);
        rig.pointer(c::vadr, vertices);
        rig.pointer(c::iadr, rig.store(std::vector<std::uint8_t>{1, 2}));
        const Addr indices = rig.data - 2;
        rig.cmd(c::prim, kSprites << 16 | 2);
        rig.run();
        CHECK(where(rig) == 240 * 136);
        // The indices move on, the vertices do not.
        CHECK(rig.ge->read(0x11C, 4) == indices + 2 && rig.ge->read(0x118, 4) == vertices);
    }
    {
        Rig rig;  // 5551 colour, 16-bit indices, weights of a byte that come first
        rig.camera();
        rig.identity(c::bonen, c::boned);
        struct V {
            std::uint8_t weight, pad;
            std::uint16_t color;
            float x, y, z;
        };
        static_assert(sizeof(V) == 16);
        rig.cmd(c::vtype, kPosF | 5u << 2 | 2u << 11 | 1u << 9);
        rig.pointer(c::vadr,
                    rig.store(std::vector<V>{{128, 0, 0x801F, -0.5f, 0.5f, 0}, {128, 0, 0x801F, 0.5f, -0.5f, 0}}));
        rig.pointer(c::iadr, rig.store(std::vector<std::uint16_t>{0, 1}));
        rig.cmd(c::prim, kSprites << 16 | 2);
        rig.run();
        CHECK(where(rig) == 240 * 136);
    }
    {
        Rig rig;  // without a colour the material's ambient colour is used; VADR goes on after PRIM
        rig.camera();
        rig.cmd(c::mac, 0x0000FF);
        rig.cmd(c::maa, 0xFF);
        rig.cmd(c::vtype, kPosF);
        rig.pointer(c::vadr, rig.store(std::vector<Place>{{-1, 1, 0}, {0, 0, 0}, {0, 0, 0}, {1, -1, 0}}));
        rig.cmd(c::prim, kSprites << 16 | 2);
        rig.cmd(c::prim, kSprites << 16 | 2);
        rig.run();
        CHECK(where(rig) == 2 * 240 * 136 && rig.rgb(10, 10) == 0x0000FF && rig.rgb(470, 260) == 0x0000FF);
    }
    {
        Rig rig;  // through mode with 16-bit positions and texture coordinates in texels
        std::vector<std::uint32_t> texels(8 * 8, kBlue);
        texels[1 * 8 + 2] = kRed;
        rig.texture(rig.store(texels), 3, 3, 8);
        struct V {
            std::uint16_t u, v;
            std::int16_t x, y, z;
        };
        rig.draw(2u | kPosS16 | kThrough, kSprites, std::vector<V>{{0, 0, 0, 0, 0}, {8, 8, 8, 8, 0}});
        rig.run();
        CHECK(rig.rgb(2, 1) == 0x0000FF && rig.rgb(3, 1) == 0xFF0000 && rig.count(kBlue) == 63);
    }
}

TEST(ge_transform) {
    const std::vector<Flat> square = {{kWhite, -0.5f, 0.5f, 0}, {kWhite, 0.5f, 0.5f, 0}, {kWhite, -0.5f, -0.5f, 0}};
    const std::uint32_t type = kColor | kPosF;
    const auto at = [](Rig& r) {
        for (int y = 0; y < 272; y++) {
            for (int x = 0; x < 480; x++) {
                if (r.rgb(x, y))
                    return std::make_pair(x, y);
            }
        }
        return std::make_pair(-1, -1);
    };
    {
        Rig rig;  // world, view and projection, one after another
        rig.camera();
        rig.matrix(c::worldn, c::worldd, 9, {0.25f, 0, 0});  // the move of the world matrix
        rig.matrix(c::viewn, c::viewd, 10, {-0.25f});
        rig.draw(type, kTriangles, square);
        rig.run();
        CHECK(at(rig) == std::make_pair(180, 102));  // -0.25 and 0.25 of the clip space
    }
    {
        Rig rig;  // two bones, each with half the weight
        rig.camera();
        rig.identity(c::bonen, c::boned);
        rig.matrix(c::bonen, c::boned, 12, {1, 0, 0, 0, 1, 0, 0, 0, 1, 0.5f, 0, 0});
        struct V {
            float w0, w1;
            std::uint32_t color;
            float x, y, z;
        };
        std::vector<V> v;
        v.reserve(square.size());
        for (const Flat& s : square)
            v.push_back({0.5f, 0.5f, s.color, s.x, s.y, s.z});
        rig.draw(type | 3u << 9 | 1u << 14, kTriangles, v);
        rig.run();
        CHECK(at(rig) == std::make_pair(180, 68));  // moved right by a quarter
    }
    {
        Rig rig;  // two shapes to morph between, weighted by WEIGHT0 and WEIGHT1
        rig.camera();
        rig.f(c::weight0, 0.75f);
        rig.f(c::weight0 + 1, 0.25f);
        std::vector<Flat> v;
        for (const Flat& s : square) {
            v.push_back(s);
            v.push_back({s.color, s.x + 1, s.y, s.z});
        }
        rig.cmd(c::vtype, type | 1u << 18);
        rig.pointer(c::vadr, rig.store(v));
        rig.cmd(c::prim, kTriangles << 16 | 3);
        rig.run();
        CHECK(at(rig) == std::make_pair(180, 68));
    }
    // Culling: the square's corners go clockwise on the screen.
    for (unsigned side = 0; side < 2; side++) {
        for (const unsigned enabled : {0u, 1u}) {
            Rig rig;
            rig.camera();
            rig.cmd(c::bce, enabled);
            rig.cmd(c::cull, side);
            rig.draw(type, kTriangles, square);
            rig.run();
            CHECK((rig.count(kWhite) > 0) == (!enabled || side == 1));
        }
    }
    {
        Rig rig;  // in a strip every other triangle is turned back
        rig.camera();
        rig.cmd(c::bce, 1);
        rig.cmd(c::cull, 1);
        rig.draw(type, kStrip,
                 std::vector<Flat>{{kWhite, -0.5f, 0.5f, 0},
                                   {kWhite, 0.5f, 0.5f, 0},
                                   {kWhite, -0.5f, -0.5f, 0},
                                   {kWhite, 0.5f, -0.5f, 0}});
        rig.run();
        CHECK(rig.count(kWhite) == 240 * 136);
    }
    // Perspective: w is -z of the view; a corner behind the eye drops the triangle unless clipping
    // is on, which cuts it at the near plane.
    for (const unsigned clip : {0u, 1u}) {
        Rig rig;
        rig.camera();
        rig.cmd(c::cle, clip);
        rig.matrix(c::projn, c::projd, 0, {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, -1, -1, 0, 0, -0.2f, 0});
        rig.draw(type, kTriangles,
                 std::vector<Flat>{{kWhite, -0.5f, -0.5f, -1}, {kWhite, 0.5f, -0.5f, -1}, {kWhite, 0, -0.5f, 1}});
        rig.run();
        CHECK((rig.count(kWhite) > 0) == (clip == 1));
    }
    {
        Rig rig;  // outside the space of 4096: the whole triangle goes
        rig.camera();
        rig.draw(type, kTriangles, std::vector<Flat>{{kWhite, -1, 1, 0}, {kWhite, 10, 1, 0}, {kWhite, -1, -1, 0}});
        rig.run();
        CHECK(rig.count(kWhite) == 0);
    }
    {
        Rig rig;  // depth through the viewport: z of 0 is the middle
        rig.camera();
        rig.cmd(c::zte, 1);
        rig.cmd(c::ztest, 1);
        rig.draw(type, kTriangles, square);
        rig.run();
        CHECK(rig.depth(200, 80) == 32767);
    }
}

TEST(ge_lights) {
    // A square facing the eye, lit; the colour at its middle.
    const auto lit = [](const std::function<void(Rig&)>& set) {
        Rig rig;
        rig.camera();
        rig.cmd(c::lte, 1);
        rig.cmd(c::mac, 0x404040);
        rig.cmd(c::mdc, 0x808080);
        rig.cmd(c::msc, 0xFFFFFF);
        rig.cmd(c::maa, 0xFF);
        rig.cmd(c::aa, 0xFF);
        for (unsigned n = 0; n < 4; n++) {
            rig.f(c::lka0 + 3 * n, 1);
            rig.f(lz(n), 1);
        }
        set(rig);
        rig.draw(kNormalF | kPosF, kSprites, std::vector<Lit>{{0, 0, 1, -0.5f, 0.5f, 0}, {0, 0, 1, 0.5f, -0.5f, 0}});
        rig.run();
        return rig.rgb(240, 136);
    };
    // Above the second corner, whose colour a sprite takes.
    const auto above = [](Rig& r, float height) {
        r.f(c::lx0, 0.5f);
        r.f(c::lx0 + 1, -0.5f);
        r.f(lz(0), height);
    };
    CHECK(lit([](Rig&) {}) == 0);
    CHECK(lit([](Rig& r) { r.cmd(c::mec, 0x102030); }) == 0x102030);
    CHECK(lit([](Rig& r) { r.cmd(c::ac, 0xFFFFFF); }) == 0x404040);
    // A directional light from the front, and one from the side.
    CHECK(lit([](Rig& r) {
              r.cmd(c::le0, 1);
              r.cmd(c::lac0 + 1, 0xFFFFFF);
          }) == 0x808080);
    CHECK(lit([](Rig& r) {
              r.cmd(c::le0 + 1, 1);
              r.cmd(c::lac0 + 4, 0xFFFFFF);
              r.f(c::lx0 + 3, 1);  // 45 degrees
          }) == 0x5B5B5B);
    // Its ambient part, and the specular highlight: the half vector is the normal here.
    CHECK(lit([](Rig& r) {
              r.cmd(c::le0 + 2, 1);
              r.cmd(c::lac0 + 6, 0xFF0000);
          }) == 0x400000);
    CHECK(lit([](Rig& r) {
              r.cmd(c::le0 + 3, 1);
              r.cmd(c::ltype0 + 3, 1);
              r.cmd(c::lac0 + 11, 0x0000FF);
              r.f(c::mk, 8);
          }) == 0x0000FF);
    // Powered diffuse: cos 45 to the second power is a half.
    CHECK(lit([](Rig& r) {
              r.cmd(c::le0, 1);
              r.cmd(c::ltype0, 2);
              r.cmd(c::lac0 + 1, 0xFFFFFF);
              r.f(c::lx0, 1);
              r.f(c::mk, 2);
          }) == 0x404040);
    // A point light falls off with distance: 1 / (0 + 0 d + 1 d squared), at d = 2.
    CHECK(lit([&](Rig& r) {
              r.cmd(c::le0, 1);
              r.cmd(c::ltype0, 1 << 8);
              r.cmd(c::lac0 + 1, 0xFFFFFF);
              above(r, 2);
              r.f(c::lka0, 0);
              r.f(c::lka0 + 2, 1);
          }) == 0x202020);
    // A spot: inside its cone, then outside.
    for (const float cutoff : {0.5f, 1.01f}) {
        CHECK(lit([&](Rig& r) {
                  r.cmd(c::le0, 1);
                  r.cmd(c::ltype0, 2 << 8);
                  r.cmd(c::lac0 + 1, 0xFFFFFF);
                  above(r, 1);
                  r.f(c::ldx0 + 2, 1);
                  r.f(c::lks0, 1);
                  r.f(c::lko0, cutoff);
              }) == (cutoff < 1 ? 0x808080u : 0u));
    }
    // A reversed normal turns from the light; the vertex colour takes the place of the material.
    CHECK(lit([](Rig& r) {
              r.cmd(c::le0, 1);
              r.cmd(c::lac0 + 1, 0xFFFFFF);
              r.cmd(c::nrev, 1);
          }) == 0);
    Rig rig;
    rig.camera();
    rig.cmd(c::lte, 1);
    rig.cmd(c::le0, 1);
    rig.cmd(c::material, 2);
    rig.cmd(c::lac0 + 1, 0xFFFFFF);
    rig.f(lz(0), 1);
    struct V {
        std::uint32_t color;
        float nx, ny, nz, x, y, z;
    };
    rig.draw(kColor | kNormalF | kPosF, kSprites,
             std::vector<V>{{kGreen, 0, 0, 1, -0.5f, 0.5f, 0}, {kGreen, 0, 0, 1, 0.5f, -0.5f, 0}});
    rig.run();
    CHECK(rig.rgb(240, 136) == 0x00FF00);
}

TEST(ge_textures) {
    // Each format, read through a sprite of one texel to the pixel.
    const auto shown = [](unsigned format, const std::vector<std::uint8_t>& bytes,
                          const std::function<void(Rig&)>& more) {
        Rig rig;
        const Addr at = rig.store(bytes);
        rig.texture(at, 3, 3, 8, format);
        more(rig);
        rig.textured(kSprites, {{0, 0, kWhite, 0, 0, 0}, {8, 8, kWhite, 8, 8, 0}});
        rig.run();
        std::vector<std::uint32_t> out;
        for (int y = 0; y < 8; y++) {
            for (int x = 0; x < 8; x++)
                out.push_back(rig.rgb(x, y));
        }
        return out;
    };
    const auto none = [](Rig&) {};
    const auto fill16 = [](std::uint16_t v) {
        std::vector<std::uint8_t> b;
        for (int n = 0; n < 64; n++) {
            b.push_back(static_cast<std::uint8_t>(v));
            b.push_back(static_cast<std::uint8_t>(v >> 8));
        }
        return b;
    };
    auto got = shown(0, fill16(0xF800), none);
    CHECK(got[0] == 0xFF0000 && got[63] == 0xFF0000);
    CHECK(shown(1, fill16(0x83E0), none)[9] == 0x00FF00);
    CHECK(shown(2, fill16(0xF00F), none)[9] == 0x0000FF);
    std::vector<std::uint8_t> full(8 * 8 * 4);
    for (int n = 0; n < 64; n++) {
        full[n * 4] = static_cast<std::uint8_t>(n);
        full[n * 4 + 3] = 255;
    }
    got = shown(3, full, none);
    CHECK(got[0] == 0 && got[10] == 10 && got[63] == 63);

    // Palettes: the index is the texel, shifted, masked and started somewhere.
    std::vector<std::uint32_t> palette(256);
    for (unsigned n = 0; n < 256; n++)
        palette[n] = 0xFF000000 | n << 8;
    const auto with_palette = [&](std::uint32_t how) {
        return [&palette, how](Rig& r) {
            const Addr at = r.store(palette);
            r.cmd(c::cbp, at);
            r.cmd(c::cbw, at >> 24 << 16);
            r.cmd(c::cload, 32);
            r.cmd(c::clut, how);
        };
    };
    std::vector<std::uint8_t> index4(8 * 4);
    index4[0] = 0x21;
    index4[4] = 0x03;
    got = shown(4, index4, with_palette(3 | 0xFF << 8 | 2 << 16));
    CHECK(got[0] == 33 << 8 && got[1] == 34 << 8 && got[8] == 35 << 8 && got[9] == 32 << 8);
    std::vector<std::uint8_t> index8(64);
    index8[1] = 200;
    got = shown(5, index8, with_palette(3 | 0xFF << 8));
    CHECK(got[1] == 200 << 8 && got[0] == 0);
    CHECK(shown(6, fill16(0x1234), with_palette(3 | 8 << 2 | 0xFF << 8))[5] == 0x12 << 8);
    std::vector<std::uint8_t> index32(8 * 8 * 4);
    index32[2] = 0x45;
    got = shown(7, index32, with_palette(3 | 16 << 2 | 0xFF << 8));
    CHECK(got[0] == 0x45 << 8 && got[1] == 0);
    // A palette of 16-bit entries, and it is taken in as CLOAD says: later changes do not count.
    {
        Rig rig;
        std::vector<std::uint16_t> table(16);
        table[0] = 0x001F;
        table[1] = 0x07E0;
        const Addr at = rig.store(table);
        rig.texture(rig.store(std::vector<std::uint8_t>(64, 1)), 3, 3, 8, 5);
        rig.cmd(c::cbp, at);
        rig.cmd(c::cbw, 0x080000);
        rig.cmd(c::cload, 1);
        rig.cmd(c::clut, 0xFF << 8);
        rig.textured(kSprites, {{0, 0, kWhite, 0, 0, 0}, {8, 8, kWhite, 8, 8, 0}});
        rig.run();
        CHECK(rig.rgb(3, 3) == 0x00FF00);
        const std::uint16_t other = 0x001F;
        CHECK(rig.bus.write_block(at + 2, ByteSpan(reinterpret_cast<const std::uint8_t*>(&other), 2)));
        rig.clear(0);
        rig.textured(kSprites, {{0, 0, kWhite, 0, 0, 0}, {8, 8, kWhite, 8, 8, 0}});
        rig.run();
        CHECK(rig.rgb(3, 3) == 0x00FF00);
    }

    // Compressed blocks: indices first, then the colours; red is in the high bits.
    const std::vector<std::uint8_t> red_green = {0x00, 0x55, 0xAA, 0xFF, 0x00, 0xF8, 0xE0, 0x07};
    const auto blocks = [&](const std::vector<std::uint8_t>& after) {
        std::vector<std::uint8_t> out;
        for (int n = 0; n < 4; n++) {
            out.insert(out.end(), red_green.begin(), red_green.end());
            out.insert(out.end(), after.begin(), after.end());
        }
        return out;
    };
    // What follows a block's colours: nothing, alpha as it is, or two levels of it and indices
    const auto alpha_part = [](unsigned format) {
        if (format == 8)
            return std::vector<std::uint8_t>{};
        if (format == 9)
            return std::vector<std::uint8_t>(8, 0xFF);
        return std::vector<std::uint8_t>{0, 0, 0, 0, 0, 0, 255, 0};
    };
    for (const unsigned format : {8u, 9u, 10u}) {
        got = shown(format, blocks(alpha_part(format)), none);
        CHECK(got[0] == 0x0000FF && got[8] == 0x00FF00 && got[16] == 0x0055AA && got[24] == 0x00AA55 &&
              got[4] == 0x0000FF);
    }
    // Alpha of the two with their own: seen by the alpha test.
    const auto alpha_is = [](std::uint32_t value) {
        return [value](Rig& r) {
            r.cmd(c::ate, 1);
            r.cmd(c::atest, 2 | value << 8 | 0xFF << 16);
        };
    };
    CHECK(shown(9, blocks(std::vector<std::uint8_t>(8, 0x88)), alpha_is(0x88))[0] == 0x0000FF);
    CHECK(shown(10, blocks({0, 0, 0, 0, 0, 0, 0x88, 0x20}), alpha_is(0x88))[0] == 0x0000FF);
    CHECK(shown(10, blocks({0, 0, 0, 0, 0, 0, 0x88, 0x20}), alpha_is(0x20))[0] == 0);
    // In a block whose first colour is not the larger, index 3 is clear.
    std::vector<std::uint8_t> clear_block;
    for (int n = 0; n < 4; n++)
        clear_block.insert(clear_block.end(), {0xFF, 0xFF, 0xFF, 0xFF, 0xE0, 0x07, 0x00, 0xF8});
    CHECK(shown(8, clear_block, [](Rig& r) {
              r.cmd(c::tme, 0);
              r.rect(0, 0, 8, 8, kRed);
              r.cmd(c::tme, 1);
              r.cmd(c::ate, 1);
              r.cmd(c::atest, 6 | 0xFF << 16);
          })[0] == 0x0000FF);

    // Swizzled: blocks of 16 bytes by 8 rows. 32 texels of 4 bytes make 8 blocks to the row.
    std::vector<std::uint32_t> straight(32 * 16);
    std::vector<std::uint32_t> swizzled(32 * 16);
    for (unsigned y = 0; y < 16; y++) {
        for (unsigned x = 0; x < 32; x++) {
            straight[y * 32 + x] = 0xFF000000 | y << 8 | x;
            swizzled[(y / 8 * 8 + x / 4) * 32 + y % 8 * 4 + x % 4] = straight[y * 32 + x];
        }
    }
    Rig rig;
    rig.texture(rig.store(swizzled), 5, 4, 32);
    rig.cmd(c::tmode, 1);
    rig.textured(kSprites, {{0, 0, kWhite, 0, 0, 0}, {32, 16, kWhite, 32, 16, 0}});
    rig.run();
    for (int y = 0; y < 16; y++) {
        for (int x = 0; x < 32; x++)
            CHECK(rig.rgb(x, y) == (straight[y * 32 + x] & 0xFFFFFF));
    }

    CHECK(!stop_of([](Rig& r) {
               r.texture(kData, 3, 3, 8, 11);
               r.rect(0, 0, 1, 1, 0);
           }).empty());
    CHECK(stop_of([](Rig& r) {
              r.texture(kData, 10, 3, 8);
              r.rect(0, 0, 1, 1, 0);
          }).empty());
    CHECK(!stop_of([](Rig& r) {
               r.texture(kData, 3, 3, 8, 8);
               r.cmd(c::tmode, 1);
               r.rect(0, 0, 1, 1, 0);
           }).empty());
    CHECK(!stop_of([](Rig& r) {
               r.texture(kData, 3, 3, 0);
               r.rect(0, 0, 1, 1, 0);
           }).empty());
}

TEST(ge_sampling) {
    // A texture of two texels by two, drawn large.
    const std::vector<std::uint32_t> four = {0xFF000000, 0xFF0000FF, 0xFF00FF00, 0xFF0000FF};
    const auto draw = [&](unsigned filter, std::uint32_t wrap, float to) {
        auto rig = std::make_unique<Rig>();
        rig->texture(rig->store(four), 1, 1, 2);
        rig->cmd(c::tfilter, filter);
        rig->cmd(c::twrap, wrap);
        rig->textured(kSprites, {{0, 0, kWhite, 0, 0, 0}, {to, to, kWhite, 16, 16, 0}});
        rig->run();
        return rig;
    };
    auto rig = draw(0, 0, 2);
    CHECK(rig->rgb(7, 0) == 0 && rig->rgb(8, 0) == 0x0000FF && rig->rgb(0, 8) == 0x00FF00);
    // Linear: the pixel at u = 1 + 1/16 is 9 sixteenths of the second texel.
    rig = draw(1 << 8, 1 | 1 << 8, 2);
    CHECK(rig->rgb(0, 0) == 0 && rig->rgb(15, 0) == 0x0000FF && rig->rgb(8, 0) == (255u * 9 >> 4));
    // Repeat or clamp beyond the edges.
    rig = draw(0, 0, 4);
    CHECK(rig->rgb(9, 0) == 0 && rig->rgb(13, 0) == 0x0000FF);
    rig = draw(0, 1, 4);
    CHECK(rig->rgb(9, 0) == 0x0000FF && rig->rgb(13, 0) == 0x0000FF);

    // A sprite given from the top right: the texture turns.
    Rig turned;
    turned.texture(turned.store(four), 1, 1, 2);
    turned.textured(kSprites, {{0, 0, kWhite, 16, 0, 0}, {2, 2, kWhite, 0, 16, 0}});
    turned.run();
    CHECK(turned.rgb(12, 4) == 0 && turned.rgb(12, 12) == 0x0000FF && turned.rgb(4, 4) == 0x00FF00);

    // Levels: each a colour of its own. 8 texels over 2 pixels is level 2.
    const auto level = [](unsigned filter, std::uint32_t tlevel, float texels) {
        Rig r;
        const std::vector<std::uint32_t> red(64, kRed);
        const std::vector<std::uint32_t> green(16, kGreen);
        const std::vector<std::uint32_t> blue(4, kBlue);
        r.texture(r.store(red), 3, 3, 8);
        const Addr g = r.store(green);
        const Addr b = r.store(blue);
        r.cmd(c::tbp0 + 1, g);
        r.cmd(c::tbw0 + 1, 0x080004);
        r.cmd(c::tsize0 + 1, 2 | 2 << 8);
        r.cmd(c::tbp0 + 2, b);
        r.cmd(c::tbw0 + 2, 0x080002);
        r.cmd(c::tsize0 + 2, 1 | 1 << 8);
        r.cmd(c::tmode, 2 << 16);
        r.cmd(c::tfilter, filter);
        r.cmd(c::tlevel, tlevel);
        r.textured(kSprites, {{0, 0, kWhite, 0, 0, 0}, {texels, texels, kWhite, 8, 8, 0}});
        r.run();
        return r.rgb(3, 3);
    };
    CHECK(level(4, 0, 8) == 0x0000FF && level(4, 0, 16) == 0x00FF00 && level(4, 0, 32) == 0xFF0000);
    CHECK(level(4, 1 | 32 << 16, 8) == 0xFF0000);  // a constant level: 2
    CHECK(level(4, 16 << 16, 8) == 0x00FF00);      // bias of one
    CHECK(level(6, 1 | 8 << 16, 8) == 0x007F7F);   // half way between 0 and 1
    CHECK(level(0, 1 | 32 << 16, 8) == 0x0000FF);  // no mipmap filter: level 0

    // In clip space a whole texture is 1, and it goes with the distance: of a floor that runs from
    // w = 1 to w = 3 the middle of the texture is three quarters up the screen's span.
    Rig deep;
    deep.camera();
    deep.cmd(c::cle, 1);
    deep.matrix(c::projn, c::projd, 0, {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, -1, -1, 0, 0, -0.2f, 0});
    deep.texture(deep.store(four), 1, 1, 2);
    struct V {
        float u, v, x, y, z;
    };
    const V nl{0, 0, -0.8f, -0.8f, -1};
    const V nr{0, 0, 0.8f, -0.8f, -1};
    const V fl{0, 1, -0.8f, 1.8f, -3};
    const V fr{0, 1, 0.8f, 1.8f, -3};
    deep.draw(kTexF | kPosF, kStrip, std::vector<V>{nl, nr, fl, fr});
    deep.run();
    // On the screen y runs from -0.8 (w 1) to 0.6 (w 3); v is a half where y = 0.25, not at -0.1.
    CHECK(deep.rgb(240, 136 - 21) == 0 && deep.rgb(240, 136 - 48) == 0x00FF00);

    // Projection: the texture matrix takes the place; environment map: the normal.
    Rig project;
    project.camera();
    project.texture(project.store(four), 1, 1, 2);
    project.cmd(c::tmap, 1);
    project.matrix(c::tgenn, c::tgend, 0, {0, 0, 0, 0, 0, 0, 0, 0, 0, 0.75f, 0.25f, 1});
    project.draw(kPosF, kSprites, std::vector<Place>{{-1, 1, 0}, {0, 0, 0}});
    project.run();
    CHECK(project.rgb(10, 10) == 0x0000FF);
    Rig environment;
    environment.camera();
    environment.texture(environment.store(four), 1, 1, 2);
    environment.cmd(c::tmap, 2);
    environment.cmd(c::tshade, 0 | 1 << 8);
    environment.f(c::lx0, -1);  // u from light 0, across the normal: a half
    environment.f(lz(1), 1);    // v from light 1, along it: 1
    environment.draw(kNormalF | kPosF, kSprites, std::vector<Lit>{{0, 0, 1, -1, 1, 0}, {0, 0, 1, 0, 0, 0}});
    environment.run();
    CHECK(environment.rgb(10, 10) == 0x0000FF);  // u = 0.5, v = 1: repeats to the upper row

    // The five texture functions on a grey vertex and a half-clear texel.
    const auto function = [](std::uint32_t tfunc) {
        Rig r;
        r.texture(r.store(std::vector<std::uint32_t>(4, 0x800040C0)), 1, 1, 2);
        r.cmd(c::tfunc, tfunc);
        r.cmd(c::tec, 0xFF0000);
        r.textured(kSprites, {{0, 0, 0xFF808080, 0, 0, 0}, {2, 2, 0xFF808080, 2, 2, 0}});
        r.run();
        return r.rgb(0, 0);
    };
    CHECK(function(0) == 0x002060);
    CHECK(function(1) == 0x0040C0);
    CHECK(function(1 | 1 << 8) == 0x4060A0);
    CHECK(function(2) == 0x806020);
    CHECK(function(3) == 0x0040C0);
    CHECK(function(4) == 0x80C0FF);
    CHECK(function(0 | 1 << 16) == 0x0040C1);
}

TEST(ge_pixels) {
    // One pixel over a ground; what comes out.
    const auto over = [](std::uint32_t ground, std::uint32_t color, const std::function<void(Rig&)>& set) {
        Rig rig;
        rig.clear(ground);
        set(rig);
        rig.rect(0, 0, 1, 1, color);
        rig.run();
        return rig.at(0, 0);
    };
    const std::uint32_t ground = 0x40204060;
    // The alpha of the picture is the stencil: drawing leaves it.
    CHECK(over(ground, 0x99102030, [](Rig&) {}) == 0x40102030);
    // Blending: source alpha and its complement, fixed colours, the equations.
    const auto blend = [&](std::uint32_t how) {
        return over(ground, 0x80A0A0A0,
                    [=](Rig& r) {
                        r.cmd(c::abe, 1);
                        r.cmd(c::blend, how);
                        r.cmd(c::fixa, 0xFFFFFF);
                        r.cmd(c::fixb, 0xFFFFFF);
                    }) &
               0xFFFFFF;
    };
    CHECK(blend(2 | 3 << 4) == 0x607080);
    CHECK(blend(0) == 0x285078);
    CHECK(blend(10 | 10 << 4) == 0xC0E0FF);
    CHECK(blend(10 | 10 << 4 | 1 << 8) == 0x806040);
    CHECK(blend(10 | 10 << 4 | 2 << 8) == 0);
    CHECK(blend(3 << 8) == 0x204060);
    CHECK(blend(4 << 8) == 0xA0A0A0);
    CHECK(blend(5 << 8) == 0x806040);
    // Alpha and colour tests.
    const auto less = [](Rig& r) {
        r.cmd(c::ate, 1);
        r.cmd(c::atest, 4 | 0x80 << 8 | 0xFF << 16);
    };
    CHECK(over(ground, 0x80FFFFFF, less) == ground);
    CHECK(over(ground, 0x7FFFFFFF, less) == 0x40FFFFFF);
    const auto green_is = [](unsigned func) {
        return [func](Rig& r) {
            r.cmd(c::cte, 1);
            r.cmd(c::ctest, func);
            r.cmd(c::cref, 0x003400);
            r.cmd(c::cmsk, 0x00FF00);
        };
    };
    CHECK(over(ground, 0xFF123456, green_is(2)) == 0x40123456);
    CHECK(over(ground, 0xFF123456, green_is(3)) == ground);
    // Stencil: the reference against what is there, and what each outcome does.
    const auto stencil = [&](std::uint32_t test, std::uint32_t ops, unsigned zfunc) {
        return over(ground, 0xFF000000, [=](Rig& r) {
            r.cmd(c::ste, 1);
            r.cmd(c::stest, test);
            r.cmd(c::sop, ops);
            r.cmd(c::zte, 1);
            r.cmd(c::ztest, zfunc);
        });
    };
    CHECK(stencil(2 | 0x40 << 8 | 0xFF << 16, 2 << 16, 1) == 0x40000000);  // equal: pass, replace
    CHECK(stencil(3 | 0x40 << 8 | 0xFF << 16, 4, 1) == 0x41204060);        // fails: increment, no colour
    CHECK(stencil(1, 3 << 8, 0) == 0xBF204060);                            // depth fails: invert
    CHECK(stencil(1, 5 << 16, 1) == 0x3F000000);                           // pass: decrement
    CHECK(stencil(1, 1 << 16, 1) == 0x00000000);
    // Logic, masks, dither.
    const auto operation = [](unsigned op) {
        return [op](Rig& r) {
            r.cmd(c::loe, 1);
            r.cmd(c::lop, op);
        };
    };
    CHECK(over(ground, 0xFFFF00FF, operation(6)) == 0x40DF409F);
    CHECK(over(ground, 0xFFFF00FF, operation(10)) == 0x40DFBF9F);
    CHECK(over(ground, 0xFF000000, [](Rig& r) { r.cmd(c::pmsk1, 0x00FF00); }) == 0x40004000);
    CHECK(over(ground, 0xFF000000, [](Rig& r) {
              r.cmd(c::pmsk2, 0xFF);
              r.cmd(c::cmode, 1 | 7 << 8);
          }) == 0x40000000);
    CHECK(over(ground, 0xFF101010, [](Rig& r) {
              r.cmd(c::dte, 1);
              r.cmd(c::dith1, 0x000D);
              r.cmd(c::dith1 + 1, 3);
          }) == 0x400D0D0D);
    for (const float depth : {0.0f, 1.0f}) {
        Rig rig;  // fog by the distance in the view
        rig.camera();
        rig.cmd(c::fge, 1);
        rig.cmd(c::fc, 0x0000FF);
        rig.f(c::fog1, 1);
        rig.f(c::fog2, 1);
        rig.draw(kColor | kPosF, kSprites, std::vector<Flat>{{kBlue, -1, 1, -depth}, {kBlue, 0, 0, -depth}});
        rig.run();
        CHECK(rig.rgb(10, 10) == (depth == 0 ? 0xFF0000u : 0x0000FFu));
    }
}

TEST(ge_transfer) {
    Rig rig;
    std::vector<std::uint32_t> source(16 * 4);
    for (unsigned n = 0; n < source.size(); n++)
        source[n] = 0x01010101 * n;
    const Addr from = rig.store(source);
    const auto copy = [&](Addr src, unsigned src_stride, unsigned sx, unsigned sy, Addr dst, unsigned dst_stride,
                          unsigned dx, unsigned dy, unsigned w, unsigned h, unsigned size32) {
        rig.cmd(c::xbp1, src);
        rig.cmd(c::xbw1, (src >> 24 << 16) | src_stride);
        rig.cmd(c::xbp2, dst);
        rig.cmd(c::xbw2, (dst >> 24 << 16) | dst_stride);
        rig.cmd(c::xpos1, sx | sy << 10);
        rig.cmd(c::xpos2, dx | dy << 10);
        rig.cmd(c::xsize, (w - 1) | (h - 1) << 10);
        rig.cmd(c::xstart, size32);
    };
    // Memory to video RAM and back, in pixels of 32 bits, then of 16.
    copy(from, 16, 1, 1, kVram, 512, 2, 3, 3, 2, 1);
    rig.run();
    CHECK(rig.at(2, 3) == source[17] && rig.at(4, 4) == source[35] && rig.at(5, 3) == 0 && rig.at(1, 3) == 0);
    const Addr back = kRam + 0x300000;
    copy(kVram, 512, 2, 3, back, 8, 0, 0, 2, 2, 1);
    copy(from, 32, 2, 0, back + 0x100, 8, 0, 0, 2, 1, 0);
    rig.run();
    std::uint32_t v;
    CHECK(rig.bus.read(back, 4, v) && v == source[17]);
    CHECK(rig.bus.read(back + 8 * 4, 4, v) && v == source[33]);
    CHECK(rig.bus.read(back + 0x100, 4, v) && v == source[1]);
}

TEST(ge_render_to_texture) {
    // What is drawn is what a later primitive samples, whether it came from another buffer or
    // from the one being drawn.
    Rig rig;
    rig.cmd(c::fbp, 0x80000);
    rig.rect(0, 0, 8, 8, kRed);
    rig.cmd(c::fbp, 0);
    rig.texture(kVram + 0x80000, 3, 3, 512);
    rig.textured(kSprites, {{0, 0, kWhite, 0, 0, 0}, {8, 8, kWhite, 8, 8, 0}});
    rig.cmd(c::fbp, 0x80000);
    rig.cmd(c::tme, 0);
    rig.rect(0, 0, 8, 8, kGreen);
    rig.cmd(c::fbp, 0);
    rig.cmd(c::tme, 1);
    rig.textured(kSprites, {{0, 0, kWhite, 8, 0, 0}, {8, 8, kWhite, 16, 8, 0}});
    // From the buffer being drawn: each copy sees the one before.
    rig.texture(kVram, 5, 3, 512);
    rig.textured(kSprites, {{0, 0, kWhite, 16, 0, 0}, {8, 8, kWhite, 24, 8, 0}});
    rig.textured(kSprites, {{16, 0, kWhite, 24, 0, 0}, {24, 8, kWhite, 32, 8, 0}});
    rig.run();
    CHECK(rig.rgb(1, 1) == 0x0000FF && rig.rgb(9, 1) == 0x00FF00);
    CHECK(rig.rgb(17, 1) == 0x0000FF && rig.rgb(25, 1) == 0x0000FF);
    // The same where the texture begins before the buffer and only reaches into it: two rows up.
    Rig into;
    into.cmd(c::fbp, 0x80000);
    into.texture(kVram + 0x80000 - 2 * 2048, 3, 3, 512);
    into.rect(0, 0, 0, 0, kRed);
    into.cmd(c::tme, 0);
    into.rect(0, 0, 8, 1, kRed);
    into.cmd(c::tme, 1);
    // Nothing but the vertices changes between the two, so only the engine can see that the
    // second must read the texture again.
    into.textured(kSprites, {{0, 2, kWhite, 0, 1, 0}, {8, 3, kWhite, 8, 2, 0}});
    into.pointer(c::vadr, into.store(std::vector<Textured>{{0, 3, kWhite, 0, 2, 0}, {8, 4, kWhite, 8, 3, 0}}));
    into.cmd(c::prim, kSprites << 16 | 2);
    into.run();
    std::uint32_t third;
    CHECK(into.bus.read(kVram + 0x80000 + 2 * 2048 + 4, 4, third) && (third & 0xFFFFFF) == 0x0000FF);
    // A texture or a copy through a mirror of the video RAM stops: the order there is not known.
    CHECK(stop_of([](Rig& r) {
              r.texture(kVram + 0x600000, 3, 3, 8);
              r.rect(0, 0, 1, 1, 0);
          }).find("mirror") != std::string::npos);
    CHECK(stop_of([](Rig& r) {
              r.cmd(c::xbp1, kData);
              r.cmd(c::xbw1, 0x080010);
              r.cmd(c::xbp2, 0x200000);
              r.cmd(c::xbw2, 0x040010);
              r.cmd(c::xstart, 1);
          }).find("mirror") != std::string::npos);
}

TEST(ge_curves) {
    // A flat patch of control points that spans a square: the surface is the square.
    const auto points = [](unsigned n) {
        std::vector<Flat> v;
        for (unsigned y = 0; y < n; y++) {
            for (unsigned x = 0; x < n; x++) {
                v.push_back({kWhite, -0.5f + static_cast<float>(x) / static_cast<float>(n - 1),
                             0.5f - static_cast<float>(y) / static_cast<float>(n - 1), 0});
            }
        }
        return v;
    };
    const auto patch = [&](unsigned command, std::uint32_t arg, const std::vector<Flat>& v, unsigned kind,
                           unsigned culling) {
        auto rig = std::make_unique<Rig>();
        rig->camera();
        rig->cmd(c::vtype, kColor | kPosF);
        rig->pointer(c::vadr, rig->store(v));
        rig->cmd(c::divide, 4 | 4 << 8);
        rig->cmd(c::ppm, kind);
        rig->cmd(c::pce, culling & 1);
        rig->cmd(c::pface, culling >> 1);
        rig->cmd(command, arg);
        rig->run();
        return rig->count(kWhite);
    };
    CHECK(patch(c::bezier, 4 | 4 << 8, points(4), 0, 0) == 240 * 136);
    CHECK(patch(c::bezier, 7 | 7 << 8, points(7), 0, 0) == 240 * 136);
    // Clamped at both ends a spline reaches its corner points; open it stops short of them.
    const int clamped = patch(c::spline, 4 | 4 << 8 | 0xF << 16, points(4), 0, 0);
    const int open = patch(c::spline, 4 | 4 << 8, points(4), 0, 0);
    CHECK(clamped == 240 * 136 && open > 0 && open < clamped / 4);
    CHECK(patch(c::spline, 5 | 6 << 8 | 0xF << 16, points(6), 0, 0) > 0);
    // Lines and points of the grid; culling of patches.
    const int lines = patch(c::bezier, 4 | 4 << 8, points(4), 1, 0);
    const int dots = patch(c::bezier, 4 | 4 << 8, points(4), 2, 0);
    CHECK(lines > 500 && lines < 3000 && dots == 25);
    const int one = patch(c::bezier, 4 | 4 << 8, points(4), 0, 1);
    const int other = patch(c::bezier, 4 | 4 << 8, points(4), 0, 3);
    CHECK(one + other == 240 * 136 && (one == 0 || other == 0));
    // A patch with no normals and no texture coordinates makes its own: lit from the front.
    Rig lit;
    lit.camera();
    lit.cmd(c::lte, 1);
    lit.cmd(c::le0, 1);
    lit.cmd(c::mdc, 0xFFFFFF);
    lit.cmd(c::lac0 + 1, 0xFFFFFF);
    lit.f(lz(0), 1);
    std::vector<Place> v;
    for (int y = 0; y < 4; y++) {
        for (int x = 0; x < 4; x++)
            v.push_back({-0.5f + static_cast<float>(x) / 3.0f, -0.5f + static_cast<float>(y) / 3.0f, 0});
    }
    lit.cmd(c::vtype, kPosF);
    lit.pointer(c::vadr, lit.store(v));
    lit.cmd(c::divide, 4 | 4 << 8);
    lit.cmd(c::bezier, 4 | 4 << 8);
    lit.run();
    CHECK(lit.rgb(240, 136) == 0xFFFFFF);
    CHECK(!stop_of([](Rig& r) {
               r.cmd(c::vtype, kPosF);
               r.cmd(c::bezier, 4 | 4 << 8);
           }).empty());
}

// A scene of everything at once, from a fixed seed: textured and blended triangles with depth,
// stencil, sprites, lines and dots.
void scene(Rig& rig, unsigned seed, bool aliased) {
    std::mt19937 random(seed);
    const auto below = [&](unsigned n) { return static_cast<float>(random() % n); };
    std::vector<std::uint32_t> texels(64 * 64);
    for (std::uint32_t& t : texels)
        t = random() | 0x80000000;
    rig.clear(0xFF102030);
    const Addr texture = rig.store(texels);
    rig.texture(texture, 6, 6, 64);
    rig.cmd(c::tfilter, 1 | 1 << 8);
    rig.cmd(c::tfunc, 0 | 1 << 8);
    rig.cmd(c::zte, 1);
    rig.cmd(c::ztest, 7);
    rig.cmd(c::abe, 1);
    rig.cmd(c::blend, 2 | 3 << 4);
    rig.cmd(c::ste, 1);
    rig.cmd(c::stest, 1);
    rig.cmd(c::sop, 4 << 16);
    rig.cmd(c::dte, 1);
    rig.cmd(c::dith1, 0x10FE);
    rig.cmd(c::dith1 + 2, 0xE2F1);
    if (aliased)
        rig.cmd(c::zbp, 0x4000);  // the depth buffer lies in the frame buffer
    for (int batch = 0; batch < 20; batch++) {
        std::vector<Textured> v;
        v.reserve(90);
        for (int n = 0; n < 90; n++) {
            v.push_back({below(128), below(128), static_cast<std::uint32_t>(random()), below(560) - 40, below(350) - 40,
                         below(65000)});
        }
        const auto shape_of = [](int n) {
            if (n % 4 == 3)
                return kLines;
            if (n % 5 == 4)
                return kPoints;
            return n % 7 == 6 ? kSprites : kTriangles;
        };
        rig.textured(shape_of(batch), v);
    }
}

TEST(ge_workers) {
    // The bytes of the video RAM are the same with any number of workers, also where frame and
    // depth buffer are the same memory.
    for (const bool aliased : {false, true}) {
        Bytes first;
        std::uint64_t pixels = 0;
        for (const unsigned workers : {1u, 8u, 3u}) {
            Rig rig(workers);
            CHECK(rig.ge->workers() == workers);
            scene(rig, 7, aliased);
            rig.run();
            const ByteSpan bytes = rig.vram->bytes();
            if (first.empty()) {
                first.assign(bytes.begin(), bytes.end());
                pixels = rig.ge->pixels();
                CHECK(pixels > 1000000);
            }
            CHECK(std::equal(bytes.begin(), bytes.end(), first.begin()) && rig.ge->pixels() == pixels);
        }
    }
}

// An engine that draws nothing, or little, has no threads: a console's stays like that until
// a title starts. 8192 pixels in one go are the least that is shared.
TEST(ge_workers_when_needed) {
    Rig rig(3);
    CHECK(rig.ge->workers() == 3 && !rig.ge->has_threads());
    rig.rect(0, 0, 128, 63, 0x112233);
    rig.run();
    CHECK(rig.rgb(127, 62) == 0x112233 && rig.ge->pixels() == 128 * 63);
    CHECK(!rig.ge->has_threads());
    rig.rect(0, 0, 128, 64, 0x445566);
    rig.run();
    CHECK(rig.rgb(127, 63) == 0x445566 && rig.ge->has_threads());
}

// With take_time: a sprite over the whole screen, as four of them were timed on a PSP (PPSSPP's page on the bus),
// with the bus at 111 MHz.
TEST(ge_takes_time) {
    const auto milliseconds = [](int what) {  // 0 filled, 1 blended, 2 from the video RAM, 3 from memory
        Rig rig;
        rig.ge->take_time([] { return 111'000'000; });
        if (what == 1) {
            rig.cmd(c::abe, 1);
            rig.cmd(c::blend, 2 | 3 << 4);
        }
        if (what >= 2) {
            rig.texture(what == 2 ? kVram + 0x100000 : rig.store(std::vector<std::uint32_t>(256 * 256, 0x123456)), 8, 8,
                        256);
            rig.cmd(c::tfilter, 1 | 1 << 8);
            rig.cmd(c::tflush);
        }
        rig.textured(kSprites, {{0, 0, kWhite, 0, 0, 0}, {256, 256, kWhite, 480, 272, 0}});
        rig.run();
        return static_cast<double>(rig.scheduler.now()) / 1e9;
    };
    const double measured[] = {0.61, 0.62, 6, 41};
    for (int what = 0; what < 4; what++) {
        const double have = milliseconds(what);
        if (std::abs(have / measured[what] - 1) > 0.06)
            throw TestFailure("sprite " + std::to_string(what) + " takes " + std::to_string(have) + " ms");
    }
    // Half the clock, twice the time.
    Rig slow;
    slow.ge->take_time([] { return 55'500'000; });
    slow.rect(0, 0, 480, 272, 1);
    slow.run();
    CHECK(std::abs(static_cast<double>(slow.scheduler.now()) / 1e9 - 2 * 0.588) < 0.01);
}

// Which lines the texture cache brings.
TEST(ge_texture_cache) {
    const auto swizzled = GeTextureClock::level(3, true, false);
    const auto linear = GeTextureClock::level(3, false, false);
    CHECK(swizzled.line < linear.line && GeTextureClock::level(3, false, true).line < swizzled.line);
    struct Shape {
        unsigned format, wide, sets_across, sets_down;  // of a line, in texels; until the sets repeat, in lines
    };
    for (const Shape s : {Shape{3, 4, 8, 2}, {0, 8, 4, 4}, {5, 16, 4, 4}, {4, 32, 2, 8}, {8, 4, 8, 2}}) {
        const auto level = GeTextureClock::level(s.format, false, true);
        GeTextureClock clock;
        const auto lines = [&](unsigned number, unsigned x, unsigned y) {
            const std::uint64_t before = clock.lines();
            clock.read(level, number, x * s.wide, y * 8);
            return clock.lines() - before;
        };
        CHECK(lines(0, 0, 0) == 1);
        CHECK(lines(0, 0, 0) == 0);
        clock.read(level, 0, s.wide - 1, 7);
        CHECK(clock.lines() == 1 && lines(1, 0, 0) == 1);  // another level is another line
        // Four of a set have room, and the fifth takes the place of the one used longest ago.
        clock.flush();
        for (unsigned n = 0; n < 4; n++)
            CHECK(lines(0, n * s.sets_across, 0) == 1);
        CHECK(lines(0, 0, 0) == 0 && lines(0, 0, s.sets_down) == 1);
        CHECK(lines(0, 0, 0) == 0 && lines(0, s.sets_across, 0) == 1);
        // All sixteen sets are different ones: 64 lines have room.
        clock.flush();
        for (int again = 0; again < 2; again++) {
            for (unsigned y = 0; y < s.sets_down * 2; y++) {
                for (unsigned x = 0; x < s.sets_across * 2; x++)
                    CHECK(lines(0, x, y) == (again ? 0 : 1));
            }
        }
    }

    // In a list: the lines stay until the program drops them, from one list to the next too.
    Rig rig;
    rig.ge->take_time([] { return 1'000'000; });
    const Addr picture = rig.store(std::vector<std::uint32_t>(32 * 32, 0x808080));
    const auto draw = [&](bool flush) {
        const Picoseconds before = rig.scheduler.now();
        rig.texture(picture, 5, 5, 32);
        if (flush) {
            rig.cmd(c::tflush);
        } else {
            rig.cmd(c::tsync);
        }
        rig.textured(kSprites, {{0, 0, kWhite, 0, 0, 0}, {32, 32, kWhite, 32, 32, 0}});
        rig.run();
        return rig.scheduler.now() - before;
    };
    draw(true);  // and the set-up
    const Picoseconds first = draw(true);
    const Picoseconds again = draw(false);
    CHECK(first - again == 32 * linear.line * 1'000'000ull && draw(true) == first);
}

// The picture is the same, whatever it is timed with.
TEST(ge_timed_pictures) {
    for (const bool aliased : {false, true}) {
        Rig timed(3);
        Rig other(3);
        timed.ge->take_time([] { return 111'000'000; });
        for (Rig* rig : {&timed, &other}) {
            scene(*rig, 11, aliased);
            rig->run();
        }
        CHECK(std::ranges::equal(timed.vram->bytes(), other.vram->bytes()) && timed.ge->pixels() == other.ge->pixels());
        CHECK(!timed.ge->has_threads());
    }
}

// Not part of the suite: how many textured pixels a second are drawn.
void speed_of(bool exact) {
    Rig rig(0, exact);
    std::vector<std::uint32_t> texels(256 * 256);
    for (unsigned n = 0; n < texels.size(); n++)
        texels[n] = 0xFF000000 | n * 2654435761u >> 8;
    const Addr texture = kRam + 0x400000;
    CHECK(rig.bus.write_block(texture,
                              ByteSpan(reinterpret_cast<const std::uint8_t*>(texels.data()), texels.size() * 4)));
    constexpr const char* kShapes[] = {"sprites", "triangles", "small sprites"};
    for (const int shape : {0, 1, 2}) {
        // Three layers over the screen: bilinear, modulated, blended, depth tested.
        rig.data = kData;
        rig.texture(texture, 8, 8, 256);
        rig.cmd(c::tfilter, 1 | 1 << 8);
        rig.cmd(c::tfunc, 0 | 1 << 8);
        rig.cmd(c::zte, 1);
        rig.cmd(c::ztest, 7);
        rig.cmd(c::abe, 1);
        rig.cmd(c::blend, 2 | 3 << 4);
        for (int layer = 0; layer < 3; layer++) {
            // Strips across the screen, or many small squares, one primitive command each.
            const int step = shape == 2 ? 16 : 32;
            const int high = shape == 2 ? 16 : 272;
            for (int y = 0; y < 272; y += high) {
                std::vector<Textured> v;
                for (int x = 0; x < 480; x += step) {
                    const auto l = static_cast<float>(x);
                    const float r = l + static_cast<float>(step);
                    const auto t = static_cast<float>(y);
                    const float b = t + static_cast<float>(high);
                    const Textured a{l / 2, t / 2, 0xC0FFFFFF, l, t, 100};
                    const Textured o{r / 2, b / 2, 0xC0FFFFFF, r, b, 100};
                    if (shape == 1) {
                        const Textured d{l / 2, b / 2, 0xC0FFFFFF, l, b, 100};
                        const Textured e{r / 2, t / 2, 0xC0FFFFFF, r, t, 100};
                        v.insert(v.end(), {a, e, d, e, o, d});
                    } else if (shape == 2) {
                        rig.textured(kSprites, {a, o});
                    } else {
                        v.insert(v.end(), {a, o});
                    }
                }
                if (!v.empty())
                    rig.textured(shape == 1 ? kTriangles : kSprites, v);
            }
        }
        rig.cmd(c::finish);
        rig.cmd(c::end);
        const std::uint64_t before = rig.ge->pixels();
        const auto start = std::chrono::steady_clock::now();
        constexpr int kFrames = 200;
        for (int frame = 0; frame < kFrames; frame++) {
            rig.start();
            rig.wait();
        }
        const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        const auto drawn = static_cast<double>(rig.ge->pixels() - before);
        std::printf("%s%s: %.0f million textured pixels a second with %u workers (%.0f frames of 3 layers a second)\n",
                    exact ? "exact " : "", kShapes[shape], drawn / seconds / 1e6, rig.ge->workers(), kFrames / seconds);
        rig.list.clear();
    }
}
MANUAL_TEST(ge_speed) {
    speed_of(false);
    speed_of(true);
}

}  // namespace

}  // namespace vitaemu
