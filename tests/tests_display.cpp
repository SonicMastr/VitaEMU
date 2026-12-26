// The way of a picture to the panel: docs/hardware/display.md.
#include <algorithm>
#include <array>
#include <cstdlib>
#include <memory>
#include <thread>
#include <vector>

#include "common/png.h"
#include "hw/display/dsi.h"
#include "hw/display/iftu.h"
#include "hw/display/picture.h"
#include "hw/gpu/lanes.h"
#include "test_util.h"

using namespace vitaemu;

namespace {
constexpr Addr kRam = 0x4000'0000;

struct Screen {
    Bus bus;
    Diagnostics diag;
    std::shared_ptr<Ram> ram;
    explicit Screen(std::size_t size = 0x20000) : ram(std::make_shared<Ram>(size)) { bus.map_ram(kRam, ram, 0, size, "ram"); }
    std::uint32_t word(Addr at) {
        std::uint32_t v = 0;
        CHECK(bus.read(at, 4, v));
        return v;
    }
};

void png_layout() {
    const std::vector<std::uint32_t> pixels{0xFF03'0201, 0x0006'0504};
    const Bytes file = png_file(2, 1, pixels);
    CHECK(Bytes(file.begin(), file.begin() + 8) == hex("89504e470d0a1a0a"));
    CHECK(Bytes(file.begin() + 8, file.begin() + 33) == hex("0000000d49484452000000020000000108020000007b40e8dd"));
    // One stored block of a row: no filter, then red, green and blue of each pixel
    CHECK(Bytes(file.begin() + 41, file.begin() + 55) == hex("7801010700f8ff00010203040506"));
    CHECK(Bytes(file.end() - 12, file.end()) == hex("0000000049454e44ae426082"));
    CHECK(throws<std::invalid_argument>([&] { png_file(2, 2, pixels); }));
}

void picture_formats() {
    Screen s;
    // Every format gives back what it was given, as far as its bits go.
    for (const std::uint32_t format : {0x1u, 0x2u, 0x4u, 0x8u, 0x10u, 0x20u, 0x40u, 0x80u, 0x1000u, 0x2000u, 0x4000u, 0x8000u, 0x100u, 0x10000u, 0x20000u, 0x200000u}) {
        CHECK(kind_of(format) != PixelKind::Unknown);
        const Surface at{format, 4, 2, {kRam, kRam + 0x1000, kRam + 0x2000}, 8, 4};
        const std::vector<std::uint16_t> all(8, 0x3FF), none(8, 0);
        Planes out;
        CHECK(store_surface(s.bus, at, {4, 2, 1, 1, {all, none, all}, {}}, Colours::Between) && load_surface(s.bus, at, out) && out.width == 4 && out.height == 2);
        CHECK(out.across == (format >= 0x10000 ? 2u : 1u) && out.down == (format == 0x10000 || format == 0x20000 ? 2u : 1u));
        for (unsigned i = 0; i < 3; i++)
            CHECK(out.c[i] == std::vector<std::uint16_t>(8 / (i ? out.across * out.down : 1), i == 1 ? 0 : 0x3FF));
        CHECK(out.alpha == std::vector<std::uint16_t>(format == 0x100 || format >= 0x10000 ? 0 : 8, 255));
    }
    CHECK(kind_of(0x3) == PixelKind::Unknown);
    s.bus.write(kRam, 4, 0x8040'20FF);
    Planes out;
    CHECK(load_surface(s.bus, {0x10, 1, 1, {kRam, 0, 0}, 0, 0}, out) && out.c[0][0] == 0x3FF && out.c[1][0] == (0x20 << 2) && out.c[2][0] == (0x40 << 2 | 1) && out.alpha[0] == 0x80);
    CHECK(!load_surface(s.bus, {0x10, 1, 1, {0x100, 0, 0}, 0, 0}, out) && !load_surface(s.bus, {0x10, 0, 1, {kRam, 0, 0}, 0, 0}, out));
}

// As the codecs of Venezia have pictures: a macroblock's 256 bytes together, and apart from them its 64 of Cb and 64 of Cr.
void picture_by_macroblocks() {
    Screen s;
    constexpr std::uint32_t kFormat = 0x8002'0000;
    const Surface at{kFormat, 32, 32, {kRam, kRam + 0x1000}, 16, 16};  // room for a third macroblock in each row
    Planes in{32, 32, 1, 1, {}, {}}, out;
    for (unsigned y = 0; y < 32; y++)
        for (unsigned x = 0; x < 32; x++) {
            in.c[0].push_back(static_cast<std::uint16_t>((y * 7 + x) << 2));
            in.c[1].push_back(static_cast<std::uint16_t>((y / 2 * 16 + x / 2) << 2));
            in.c[2].push_back(static_cast<std::uint16_t>((255 - y / 2 * 16 - x / 2) << 2));
        }
    s.ram->bytes()[0x250] = 0x5A;
    CHECK(store_surface(s.bus, at, in, Colours::Between));
    const auto byte = [&](Addr offset) { return s.ram->bytes()[offset]; };
    CHECK(byte(1) == 1 && byte(16) == 7 && byte(256) == 16 && byte(3 * 256 + 17) == 17 * 7 + 1);
    CHECK(byte(0x1000 + 9) == 17 && byte(0x1000 + 64 + 9) == 255 - 17 && byte(0x1000 + 128) == 8 && byte(0x1000 + 3 * 128) == 128);
    CHECK(byte(0x250) == 0x5A);  // what is between the rows stays
    CHECK(load_surface(s.bus, at, out) && out.width == 32 && out.height == 32 && out.across == 2 && out.down == 2 && out.alpha.empty());
    for (unsigned y = 0; y < 32; y++)
        for (unsigned x = 0; x < 32; x++)
            for (unsigned i = 0; i < 3; i++)
                CHECK((i ? out.c[i][y / 2 * 16 + x / 2] : out.c[0][y * 32 + x]) >> 2 == in.c[i][y * 32 + x] >> 2);
    CHECK(kind_of(kFormat) == PixelKind::Converted && kind_of(0x8001'0000) == PixelKind::Unknown);
    CHECK(!load_surface(s.bus, {kFormat, 24, 32, {kRam, kRam + 0x1000}, 0, 0}, out) && !load_surface(s.bus, {kFormat, 32, 24, {kRam, kRam + 0x1000}, 0, 0}, out));
    CHECK(!store_surface(s.bus, {kFormat, 32, 32, {kRam, kRam + 0x1000}, 8, 16}, in, Colours::Between));
}

// As the VIP leaves a picture: lines of 8 KB, a macroblock 32 bytes wide and 12 lines high; the
// even lines on the left of each half, and three of its lines are two of the picture's with
// their colours in between. The first pixel is at the last byte of eight.
void picture_from_the_vip() {
    Screen s;
    const auto put = [&](unsigned x, unsigned y, bool colour, std::uint32_t value) {
        const unsigned column = 8 + x / 16 * 4 + x % 16 / 8 * 2 + y % 2, field = y / 2;
        const unsigned line = 2 + (colour ? field * 3 + 1 : field / 2 * 3 + field % 2 * 2);
        CHECK(s.bus.write(kRam + line * 0x2000 + column * 8 + 7 - x % 8, 1, value));
    };
    for (unsigned y = 0; y < 16; y++)
        for (unsigned x = 0; x < 32; x++)
            put(x, y, false, (y * 32 + x) & 0xFF);
    for (unsigned y = 0; y < 8; y++)
        for (unsigned x = 0; x < 32; x++)
            put(x, y, true, (x % 2 ? 0x80 : 0) + y * 16 + x / 2);
    CHECK(kind_of(kVipPicture) == PixelKind::Converted);
    const auto right = [&](const Surface& from) {
        Planes out;
        if (!load_surface(s.bus, from, out) || out.width != 32 || out.height != from.height || out.across != 2 || out.down != 2 || !out.alpha.empty())
            return false;
        for (unsigned y = 0; y < from.height; y++)
            for (unsigned x = 0; x < 32; x++) {
                const std::size_t colour = y / 2 * 16 + x / 2;
                const int blue = static_cast<int>(y / 2 * 16 + x / 2), bright = static_cast<int>((y * 32 + x) & 0xFF);
                if (out.c[0][y * 32 + x] >> 2 != bright || out.c[1][colour] >> 2 != blue || out.c[2][colour] >> 2 != 0x80 + blue)
                    return false;
            }
        return true;
    };
    // The line's low twelve bits, the column, the line's high four; where line 0 is, is apart.
    const Surface at{kVipPicture, 32, 16, {8 << 15 | 2 << 3, kRam}, 0, 0};
    CHECK(right(at));
    CHECK(right({kVipPicture, 32, 14, {0x2000'0000 | 8 << 15 | 2 << 3, kRam}, 0, 0}));
    CHECK(right({kVipPicture, 32, 16, {0x0200'0000 | 8 << 15 | 2 << 3, kRam - 0x200'0000}, 0, 0}));
    Planes out;
    CHECK(!load_surface(s.bus, {kVipPicture, 32, 16, {8 << 15 | 5 << 3, kRam}, 0, 0}, out));     // past the memory
    CHECK(!load_surface(s.bus, {kVipPicture, 32, 16, {8 << 15 | 2 << 3 | 4, kRam}, 0, 0}, out));  // not at a whole column
    CHECK(!load_surface(s.bus, {kVipPicture, 24, 16, {8 << 15 | 2 << 3, kRam}, 0, 0}, out));     // not whole macroblocks
    CHECK(!load_surface(s.bus, {kVipPicture, 32, 16, {1020 << 15 | 2 << 3, kRam}, 0, 0}, out));    // past the line's end

    // The engine asks where the memory begins.
    IftuConverter engine(s.bus, s.diag);
    unsigned asked = 9;
    engine.vip_memory = [&](unsigned space) { asked = space; return kRam; };
    const std::pair<Addr, std::uint32_t> all[] = {{0x200, 0x2000'0000 | 8 << 15 | 2 << 3}, {0x240, kVipPicture}, {0x244, 32}, {0x248, 16},
        {0x280, kRam + 0x1'E000}, {0x284, kRam + 0x1'E400}, {0x2A0, 0x10000}, {0x2A4, 32}, {0x2A8, 16}, {0x2C0, 0x10000}, {0x2C4, 0x10000}};
    for (const auto& [offset, value] : all)
        engine.write(offset, 4, value);
    engine.write(0, 4, 1);
    CHECK(!s.diag.stopped() && asked == 1);
    CHECK(s.word(kRam + 0x1'E000) == 0x0302'0100 && s.word(kRam + 0x1'E400) == 0x8101'8000);
}

// The converter has a short way for a film's pictures, whose bytes only change places. What comes
// out is what went in, as the readers of both formats see it, and nothing else is touched.
void picture_rearranged() {
    constexpr std::uint32_t kSize = 0x4'0000, kLuma = 0x3'0000, kColour = 0x3'8000, kY = kRam + kLuma, kC = kRam + kColour;
    for (const unsigned width : {16u, 32u, 48u})
        for (const unsigned height : {2u, 13u, 14u, 16u, 30u, 32u})
            for (const unsigned padding : {0u, 24u})
                for (const std::uint32_t filter : {0u, 1u}) {
                    Screen s(kSize);
                    std::uint32_t v = width * height;
                    for (Addr at = kRam; at < kRam + kSize; at += 4)
                        s.bus.write(at, 4, v = v * 1664525 + 1013904223);
                    const Surface from{kVipPicture, width, height, {5 << 15, kRam}, 0, 0}, to{0x10000, width, height, {kY, kC}, padding, 2 * padding};
                    Planes before, after;
                    CHECK(load_surface(s.bus, from, before));
                    const Bytes all(s.ram->bytes().begin(), s.ram->bytes().end());
                    IftuConverter engine(s.bus, s.diag);
                    engine.vip_memory = [](unsigned) { return kRam; };
                    const std::pair<Addr, std::uint32_t> words[] = {{0x180, filter}, {0x200, 5 << 15}, {0x240, kVipPicture}, {0x244, width}, {0x248, height},
                        {0x280, kY}, {0x284, kC}, {0x2A0, 0x10000}, {0x2A4, width}, {0x2A8, height}, {0x2B4, padding}, {0x2B8, 2 * padding}, {0x2C0, 0x10000}, {0x2C4, 0x10000}};
                    for (const auto& [offset, value] : words)
                        engine.write(offset, 4, value);
                    engine.write(0, 4, 1);
                    CHECK(!s.diag.stopped() && load_surface(s.bus, to, after));
                    CHECK(before.c[0] == after.c[0] && before.c[1] == after.c[1] && before.c[2] == after.c[2]);
                    // The rest of memory stays as it was, the ends of the lines too.
                    std::size_t same = 0;
                    for (std::size_t at = 0; at < all.size(); at++) {
                        const std::size_t y = at - kLuma, c = at - kColour;
                        const bool given = at >= kColour ? c / (width + 2 * padding) < height / 2 && c % (width + 2 * padding) < width
                                                         : at >= kLuma && y / (width + padding) < height && y % (width + padding) < width;
                        CHECK(given || s.ram->bytes()[at] == all[at]);
                        same += !given;
                    }
                    CHECK(same == all.size() - width * height - std::size_t{width} * (height / 2));
                }
    // It says no, and writes nothing, where there is more to do or where it cannot.
    Screen s(kSize);
    const Surface from{kVipPicture, 16, 16, {0, kRam}, 0, 0}, to{0x10000, 16, 16, {kY, kC}, 0, 0};
    s.bus.write(kRam, 4, 0x01020304);
    const Bytes all(s.ram->bytes().begin(), s.ram->bytes().end());
    const auto refuses = [&](Surface a, Surface b) { return !rearrange(s.bus, a, b) && std::ranges::equal(s.ram->bytes(), all); };
    Surface other = to;
    other.format = 0x20000;
    CHECK(refuses(from, other));
    other = to, other.width = 32;
    CHECK(refuses(from, other));
    other = to, other.at[1] = kRam + kSize - 16;  // its colours do not fit in
    CHECK(refuses(from, other));
    other = to, other.at[0] = kRam + 0x2000;          // over the source
    CHECK(refuses(from, other));
    other = from, other.at[1] = kRam + 0x3'0000;      // the source does not fit in
    CHECK(refuses(other, to));
    CHECK(rearrange(s.bus, from, to) && s.bus.ram(kY, 8)[4] == 1);
}

// One bank of a plane: a source of 32 bits a pixel on a target of the same size.
template <typename D>
void set_bank(D& iftu, Addr bank, std::uint32_t at, unsigned width, unsigned height) {
    const std::pair<Addr, std::uint32_t> all[] = {{0x00, at}, {0x40, 0x10}, {0x44, width}, {0x48, height}, {0xA0, 0x10}, {0xA4, width}, {0xA8, height}, {0xC0, 0x10000}, {0xC4, 0x10000}};
    for (const auto& [offset, value] : all)
        iftu.write(bank + offset, 4, value);
}

// Matrices that change nothing, as the driver sets them for a panel.
void set_ones(IftuHead& head) {
    for (const Addr plane : {0x0000u, 0x1000u}) {
        for (const Addr one : {0x10Cu, 0x11Cu, 0x12Cu, 0x138u, 0x148u, 0x158u})
            head.write(plane + one, 4, 0x200);
        head.write(plane + 0x15C, 4, 0x3FF);
        head.write(plane + 0x164, 4, 0x3FF);
    }
}

void iftu_planes() {
    Screen s;
    IftuHead head(0, s.bus, s.diag);
    set_ones(head);
    std::vector<std::pair<unsigned, bool>> line;
    head.on_interrupt = [&](unsigned plane, bool level) { line.emplace_back(plane, level); };
    s.bus.write(kRam, 4, 0xFF00'00FF);
    s.bus.write(kRam + 4, 4, 0xFF00'FF00);
    s.bus.write(kRam + 0x100, 4, 0x80FF'0000);  // for the plane above
    s.bus.write(kRam + 0x104, 4, 0x00FF'FFFF);
    s.bus.write(kRam + 0x200, 4, 0xFF12'3456);
    Picture p;
    CHECK(!head.picture(p));
    set_bank(head, 0x200, kRam, 2, 1);
    set_bank(head, 0x300, kRam + 0x200, 1, 1);
    head.write(0x50, 4, 1);
    head.write(0x2000, 4, 1);
    head.fetch();
    CHECK(head.picture(p) && p.width == 2 && p.height == 1 && (p.pixels == std::vector<std::uint32_t>{0xFF00'00FF, 0xFF00'FF00}));
    CHECK((line == std::vector<std::pair<unsigned, bool>>{{0, true}}) && head.read(0x40, 4) == 1);
    head.write(0x40, 4, 0);
    CHECK(line.size() == 2);
    // The other bank is shown from the next picture on.
    head.write(0x2010, 4, 1);
    CHECK(head.picture(p) && p.width == 2);
    head.fetch();
    CHECK(head.picture(p) && p.width == 1 && p.pixels[0] == 0xFF12'3456);
    head.write(0x2010, 4, 0);
    head.fetch();
    // The second plane over the first, by its own alpha, or whole
    set_bank(head, 0x1200, kRam + 0x100, 2, 1);
    CHECK(head.picture(p) && (p.pixels == std::vector<std::uint32_t>{0xFFFF'0000, 0xFFFF'FFFF}));
    head.write(0x2004, 4, 1);
    head.write(0x2020, 4, 4);
    head.write(0x10A0, 4, 1);
    CHECK(head.picture(p) && (p.pixels[0] & 0xFF) == 0x7F && (p.pixels[0] >> 16 & 0xFF) == 0x80 && p.pixels[1] == 0xFF00'FF00);
    // ... by one alpha for all of it
    head.write(0x10A0, 4, 0);
    head.write(0x108C, 4, 0x80);
    CHECK(head.picture(p) && (p.pixels[1] & 0xFF) == 0x80 && (p.pixels[1] >> 8 & 0xFF) == 0xFF && (p.pixels[1] >> 16 & 0xFF) == 0x80);
    // ... already multiplied by it: what is under it is added
    head.write(0x10A0, 4, 1);
    head.write(0x2020, 4, 2);
    CHECK(head.picture(p) && (p.pixels[0] & 0xFF) == 0x7F && (p.pixels[0] >> 16 & 0xFF) == 0xFF && p.pixels[1] == 0xFFFF'FFFF);
    head.write(0x2020, 4, 1);
    CHECK(!s.diag.stopped() && !head.picture(p) && s.diag.stopped());
    head.write(0x2020, 4, 2);
    head.write(0x1240, 4, 0x3);
    CHECK(!head.picture(p));
}

// "Invert Colors": the display driver turns every colour round in the matrix of both planes, and the
// shell has them put together in way 0, where it has 2 before.
void iftu_inverted() {
    Screen s;
    IftuHead head(0, s.bus, s.diag);
    for (const Addr plane : {0x0000u, 0x1000u}) {
        for (const Addr one : {0x138u, 0x148u, 0x158u})
            head.write(plane + one, 4, 0xFFFF'FE00);  // less 1, as the driver writes it
        for (const Addr most : {0x130u, 0x134u, 0x15Cu, 0x164u})
            head.write(plane + most, 4, 0x3FF);
        head.write(plane + 0x180, 4, 1);
    }
    const std::uint32_t under[4] = {0xFF00'00FF, 0xFFFF'FFFF, 0xFF00'0000, 0xFF20'4060}, over[4] = {0x0000'0000, 0xFF10'2030, 0x8000'0000, 0x8000'0000};
    for (unsigned i = 0; i < 4; i++) {
        s.bus.write(kRam + 4 * i, 4, under[i]);
        s.bus.write(kRam + 0x100 + 4 * i, 4, over[i]);
    }
    set_bank(head, 0x200, kRam, 4, 1);
    set_bank(head, 0x1200, kRam + 0x100, 4, 1);
    for (const Addr bank : {0x200u, 0x1200u})
        head.write(bank + 0xA0, 4, 0x2000);
    head.write(0x2000, 4, 1);
    head.write(0x2004, 4, 1);
    head.write(0x2020, 4, 0);
    head.write(0x10A0, 4, 1);
    Picture p;
    CHECK(head.picture(p) && !s.diag.stopped());
    CHECK(p.pixels[0] == 0xFFFF'FF00);  // what is under it, turned round
    CHECK(p.pixels[1] == 0xFFEF'DFCF);  // what covers it, turned round
    CHECK(p.pixels[2] == 0xFFFF'FFFF);  // half a shadow on black
    CHECK(p.pixels[3] == 0xFFEF'DFCF);  // half a shadow: half as dark, then turned round
    // Only the panel's own plane: the other is off
    head.write(0x24C, 4, 1);
    CHECK(head.picture(p) && p.pixels[1] == 0xFFEF'DFCF && !s.diag.stopped());
    // The lower two bits are the way (docs/STANDINS.md, 99, 343); not all are known
    for (const std::uint32_t way : {1u, 3u, 5u, 6u, 8u}) {
        Screen other;
        IftuHead one(0, other.bus, other.diag);
        set_ones(one);
        set_bank(one, 0x200, kRam, 1, 1);
        set_bank(one, 0x1200, kRam, 1, 1);
        one.write(0x2000, 4, 1);
        one.write(0x2004, 4, 1);
        one.write(0x2020, 4, way);
        CHECK(!one.picture(p) && other.diag.stopped() && other.diag.report().detail.find("way " + std::to_string(way)) != std::string::npos);
    }
}

// Pictures that are shown as they are take a shorter way. The same with a line more in
// memory, cut off again, takes the long one.
void iftu_quick_planes() {
    Screen s;
    IftuHead head(0, s.bus, s.diag);
    std::uint32_t v = 12345;
    for (unsigned i = 0; i < 2048; i++)
        s.bus.write(kRam + 4 * i, 4, i % 7 == 0 ? i << 8 : i % 7 == 1 ? 0xFF000000 | i : v = v * 1664525 + 1013904223);
    head.write(0x2000, 4, 1);
    set_ones(head);
    constexpr std::uint32_t kFormats[][2] = {{0x10, 0x10}, {0x20, 0x10}, {0x10, 0x2000}, {0x20, 0x2000}, {0x1000, 0x2000}, {0x2000, 0x10}};
    for (unsigned round = 0; round < 2; round++)
        for (const auto& [format, target] : kFormats)
            for (const std::uint32_t way : {0u, 2u, 4u, 0x80u})  // 0x80: not blended
                for (const std::uint32_t own : {0u, 1u})
                    for (const unsigned both : {1u, 2u, 3u}) {  // which planes show
                        Picture pictures[2];
                        for (const std::uint32_t cut : {0u, 1u}) {
                            set_bank(head, 0x200, kRam, 32, 15);
                            set_bank(head, 0x1200, kRam + 0x1000, 32, 15);
                            for (const Addr plane : {0x0000u, 0x1000u}) {
                                head.write(plane + 0x240, 4, format);
                                head.write(plane + 0x2A0, 4, target);
                                head.write(plane + 0x248, 4, 15 + cut);
                                head.write(plane + 0x264, 4, cut);
                                head.write(plane + 0x254, 4, 8);
                            }
                            head.write(0x024C, 4, !(both & 1));
                            head.write(0x124C, 4, !(both & 2));
                            head.write(0x2004, 4, way != 0x80);
                            head.write(0x2020, 4, way);
                            head.write(0x10A0, 4, own);
                            head.write(0x108C, 4, 0x55);
                            allow_eights(round);
                            CHECK(head.picture(pictures[cut]));
                        }
                        CHECK(pictures[0].width == 32 && pictures[0].height == 15 && pictures[0].pixels.size() == 480);
                        CHECK(pictures[0].pixels == pictures[1].pixels);
                    }
    allow_eights(true);
}

// What is to be drawn later is drawn from the memory as it is then, on another thread and even
// when the bus is gone.
void iftu_glance() {
    Glance it;
    std::weak_ptr<Ram> ram;
    {
        Screen s;
        IftuHead head(0, s.bus, s.diag);
        set_ones(head);
        CHECK(!head.glance(it));  // it is off
        set_bank(head, 0x200, kRam, 2, 1);
        set_bank(head, 0x1200, kRam + 0x100, 2, 1);
        head.write(0x2000, 4, 1);
        head.write(0x2004, 4, 1);
        head.write(0x2020, 4, 2);
        head.write(0x10A0, 4, 1);
        s.bus.write(kRam, 4, 0xFF00'00FF);
        CHECK(head.glance(it));
        s.bus.write(kRam + 4, 4, 0xFF00'FF00);
        s.bus.write(kRam + 0x100, 4, 0xFF56'3412);
        Picture now;
        CHECK(head.picture(now) && (now.pixels == std::vector<std::uint32_t>{0xFF56'3412, 0xFF00'FF00}));
        // Anything that has to be converted, or that is not known, is for picture().
        Glance none;
        head.write(0x2C0, 4, 0x8000);
        CHECK(!head.glance(none) && !s.diag.stopped());
        head.write(0x2C0, 4, 0x10000);
        head.write(0x2020, 4, 1);
        CHECK(!head.glance(none) && !s.diag.stopped());
        ram = s.ram;
    }
    CHECK(!ram.expired());
    Picture later;
    std::thread([&] { it.draw(later); }).join();
    CHECK(later.width == 2 && later.height == 1 && (later.pixels == std::vector<std::uint32_t>{0xFF56'3412, 0xFF00'FF00}));
    it = {};
    CHECK(ram.expired());
}

// One picture over another: every alpha and value, eight at a time and one by one
void iftu_mixes() {
    for (const bool at_once : {false, true}) {
        allow_eights(at_once);
        for (const bool added : {false, true})
            for (std::uint32_t alpha = 0; alpha < 256; alpha++) {
                std::vector<std::uint32_t> above(261), under(261), own, all;
                for (std::uint32_t n = 0; n < 256; n++)
                    above[n] = alpha << 24 | n | (n * 7 + 3 & 255) << 8 | (255 - n) << 16, under[n] = (n * 31 + alpha) * 0x10204 & 0xFF'FFFF;
                own = all = under;
                mix_over(above.data(), own.data(), 256 + 3, -1, added);
                for (std::uint32_t& w : above)
                    w ^= 0x5A00'0000;  // which does not count then
                mix_over(above.data(), all.data(), 256, static_cast<int>(alpha), added);
                CHECK(own[256] == 0xFF00'0000 && own[258] == 0xFF00'0000 && own[259] == 0 && all[256] == 0);
                const auto wide = [](std::uint32_t w, unsigned at) { return (w >> at & 255) << 2 | (w >> at & 255) >> 6; };
                for (std::uint32_t n = 0; n < 256; n++) {
                    std::uint32_t to = 0xFF00'0000;
                    for (unsigned at = 0; at < 24; at += 8)
                        to |= std::min(1023u, (wide(above[n], at) * (added ? 255 : alpha) + wide(under[n], at) * (255 - alpha) + 127) / 255) >> 2 << at;
                    CHECK(own[n] == to && all[n] == to);
                }
            }
    }
}

void iftu_converts() {
    Screen s;
    IftuConverter iftu(s.bus, s.diag);
    bool line = false;
    iftu.on_interrupt = [&](bool level) { line = level; };
    for (std::uint32_t n = 0; n < 4; n++)
        s.bus.write(kRam + 4 * n, 4, n * 0x40);
    set_bank(iftu, 0x200, kRam, 2, 2);
    iftu.write(0x280, 4, kRam + 0x100);
    iftu.write(0x2A4, 4, 4);  // twice as large
    iftu.write(0x2A8, 4, 4);
    iftu.write(0x2C0, 4, 0x8000);
    iftu.write(0x2C4, 4, 0x8000);
    iftu.write(0x8C, 4, 0x7F);
    iftu.write(0x50, 4, 1);
    iftu.write(0x00, 4, 1);
    CHECK(line && iftu.read(0x00, 4) == 0 && !s.diag.stopped());
    for (unsigned y = 0; y < 4; y++)
        for (unsigned x = 0; x < 4; x++)
            CHECK(s.word(kRam + 0x100 + 16 * y + 4 * x) == (0x7F00'0000 | (y / 2 * 2 + x / 2) * 0x40));
    iftu.write(0x40, 4, 0);
    CHECK(!line);
    iftu.write(0x280, 4, 0x100);
    iftu.write(0x00, 4, 1);
    CHECK(s.diag.stopped());
}

// The two matrices: at 0x104 the one for a source of Y, Cb and Cr, whose first two words are
// taken off what comes in; at 0x130 the one for a source of red, green and blue, whose two are
// added to what goes out, within its limits. The numbers are those of BT.601.
void iftu_matrices() {
    Screen s;
    IftuConverter iftu(s.bus, s.diag);
    const auto reg = [&](Addr offset, std::uint32_t value) { iftu.write(offset, 4, value); };
    const auto matrix = [&](Addr at, const std::array<int, 9>& m) {
        reg(at, 64);
        reg(at + 4, 514);
        for (unsigned i = 0; i < 9; i++)
            reg(at + 8 + 4 * i, static_cast<std::uint32_t>(m[i]) & 0xFFF);  // as the driver writes them
    };
    constexpr Addr kPacked = kRam + 0x400, kBack = kRam + 0x800;
    // White, red, blue and green, each two pixels wide, in three planes
    const std::uint8_t luma[8] = {235, 235, 81, 81, 41, 41, 145, 145}, blue[4] = {128, 90, 240, 54}, red[4] = {128, 240, 110, 34};
    for (unsigned i = 0; i < 8; i++)
        s.ram->bytes()[i] = luma[i];
    for (unsigned i = 0; i < 4; i++)
        s.ram->bytes()[0x100 + i] = blue[i], s.ram->bytes()[0x200 + i] = red[i];
    const auto job = [&](const Surface& from, const Surface& to) {
        for (const auto& [bank, of] : {std::pair{0x200u, from}, {0x280u, to}}) {
            for (unsigned i = 0; i < 3; i++)
                reg(bank + 4 * i, static_cast<std::uint32_t>(of.at[i]));
            const Addr kind = bank == 0x200 ? 0x240 : 0x2A0;
            reg(kind, of.format);
            reg(kind + 4, of.width);
            reg(kind + 8, of.height);
        }
        reg(0x2C0, 0x10000);
        reg(0x2C4, 0x10000);
        reg(0x00, 1);
    };
    const Surface planes{0x200000, 8, 1, {kRam, kRam + 0x100, kRam + 0x200}, 0, 0};
    const Surface packed{0x10, 8, 1, {kPacked, 0, 0}, 0, 0};
    reg(0x8C, 0xFF);
    reg(0x15C, 943), reg(0x160, 64);  // of Y
    reg(0x164, 963), reg(0x168, 64);  // of Cb and Cr
    matrix(0x130, {132, 258, 50, -76, -149, 225, 225, -188, -36});
    matrix(0x104, {596, 0, 817, 596, -200, -416, 596, 1033, 0});
    job(planes, packed);
    CHECK(!s.diag.stopped());
    for (unsigned i = 0; i < 8; i++)
        CHECK(s.word(kPacked + 4 * i) == (i < 2 ? 0xFFFF'FFFF : i < 4 ? 0xFF00'00FF : i < 6 ? 0xFFFF'0000 : 0xFF00'FF00));
    // What the picture leaves of the target is the background, a colour of the source's kind:
    // the JPEG driver has black as 64, 514, 514. Less brightness than that is no less than black
    for (const auto& [y, colour, wanted] : {std::array{64u, 514u, 0xFF00'0000u}, std::array{943u, 514u, 0xFFFF'FFFFu}, std::array{0u, 0u, 0xFF00'9A00u}}) {
        reg(0x80, y), reg(0x84, colour), reg(0x88, colour);
        job(planes, {0x10, 10, 1, {kPacked, 0, 0}, 0, 0});
        CHECK(!s.diag.stopped() && s.word(kPacked) == 0xFFFF'FFFF && s.word(kPacked + 32) == wanted && s.word(kPacked + 36) == wanted);
    }
    // And back
    job(packed, {0x200000, 8, 1, {kBack, kBack + 0x100, kBack + 0x200}, 0, 0});
    CHECK(!s.diag.stopped());
    const auto near = [&](Addr at, int wanted) { return std::abs(s.ram->bytes()[at - kRam] - wanted) <= 1; };
    for (unsigned i = 0; i < 8; i++)
        CHECK(near(kBack + i, luma[i]));
    for (unsigned i = 0; i < 4; i++)
        CHECK(near(kBack + 0x100 + i, blue[i]) && near(kBack + 0x200 + i, red[i]));
    // A matrix of nothing makes black, as was measured on a console
    matrix(0x104, {});
    job(planes, packed);
    CHECK(!s.diag.stopped() && s.word(kPacked) == 0xFF00'0000 && s.word(kPacked + 28) == 0xFF00'0000);
}

// Which matrix, if any: by the kinds of the two formats. 0x1000-0x8000 are packed, but of the
// kind of Y, Cb and Cr. Halving at 0x104, a quarter at 0x130.
void iftu_kinds() {
    Screen s;
    IftuConverter iftu(s.bus, s.diag);
    for (unsigned i = 0; i < 9; i += 4)
        iftu.write(0x10C + 4 * i, 4, 0x100), iftu.write(0x138 + 4 * i, 4, 0x80);
    iftu.write(0x15C, 4, 0x3FF);
    iftu.write(0x164, 4, 0x3FF);
    iftu.write(0x8C, 4, 0xFF);
    const auto converted = [&](std::uint32_t from, std::uint32_t to) {
        for (const Addr at : {0x800u, 0x840u, 0x880u})
            s.bus.write(kRam + at, 4, 0);
        set_bank(iftu, 0x200, kRam, 2, 2);
        for (unsigned i = 0; i < 3; i++)
            iftu.write(0x200 + 4 * i, 4, kRam + 0x40 * i), iftu.write(0x280 + 4 * i, 4, kRam + 0x800 + 0x40 * i);
        iftu.write(0x240, 4, from);
        iftu.write(0x2A0, 4, to);
        iftu.write(0x00, 4, 1);
        CHECK(!s.diag.stopped());
        return s.ram->bytes()[0x800];
    };
    for (const std::uint32_t on : {0u, 1u}) {  // the bit that is said to turn the matrices on
        iftu.write(0x100, 4, on);
        for (unsigned i = 0; i < 0x100; i += 4)
            s.bus.write(kRam + i, 4, 0x8080'8080);
        for (const std::uint32_t packed : {0x10u, 0x20u, 0x100u}) {
            for (const std::uint32_t other : {0x1000u, 0x2000u, 0x10000u, 0x20000u, 0x200000u})
                CHECK(converted(packed, other) == 0x20 && converted(other, packed) == 0x40);
            CHECK(converted(packed, 0x10) == 0x80);
        }
        for (const std::uint32_t a : {0x1000u, 0x2000u, 0x10000u, 0x20000u, 0x200000u})
            for (const std::uint32_t b : {0x1000u, 0x2000u, 0x10000u, 0x20000u, 0x200000u})
                CHECK(converted(a, b) == 0x80);
    }
    // For a panel the driver has a matrix ready for two of one kind, which the converter does not use: that stops
    for (const auto& [from, block] : {std::pair{0x2000u, 0x10Cu}, {0x10u, 0x138u}}) {
        Diagnostics diag;
        IftuHead head(0, s.bus, diag);
        set_ones(head);
        head.write(0x2000, 4, 1);
        set_bank(head, 0x200, kRam, 2, 2);
        head.write(0x240, 4, from);
        head.write(0x2A0, 4, from);
        Picture p;
        CHECK(head.picture(p) && p.pixels[0] == 0xFF80'8080 && !diag.stopped());
        head.write(block, 4, 0x1FF);
        CHECK(!head.picture(p) && diag.stopped());
    }
    // The quick way for a panel takes the matrix of the source's kind too
    {
        Diagnostics diag;
        IftuHead head(0, s.bus, diag);
        set_ones(head);
        head.write(0x2000, 4, 1);
        set_bank(head, 0x200, kRam, 2, 2);
        head.write(0x240, 4, 0x2000);
        Picture p;
        CHECK(head.picture(p) && p.pixels[0] == 0xFF80'8080);
        for (const Addr one : {0x10Cu, 0x11Cu, 0x12Cu})
            head.write(one, 4, 0x100);
        CHECK(head.picture(p) && p.pixels[0] == 0xFF40'4040 && !diag.stopped());
    }
    // Nor does a panel take red and blue in each other's places
    for (const std::uint32_t to : {0x10u, 0x2000u, 0x40u, 0x8000u, 0x20u, 0x80u, 0x1000u, 0x4000u, 0x1u, 0x10000u}) {
        Diagnostics diag;
        IftuHead head(0, s.bus, diag);
        set_ones(head);
        head.write(0x2000, 4, 1);
        set_bank(head, 0x200, kRam, 2, 2);
        head.write(0x2A0, 4, to);
        Picture p;
        const bool fine = to == 0x10 || to == 0x2000 || to == 0x40 || to == 0x8000;
        CHECK(head.picture(p) == fine && diag.stopped() == !fine);
    }
}

// Commands 5 and 13: of what would come out only lines 0, 2, ... or 1, 3, ..., one after another. The
// registers have the height of both together.
void iftu_fields() {
    Screen s;
    const auto put = [&](unsigned x, unsigned y, bool colour, std::uint32_t value) {
        const unsigned column = x / 16 * 4 + x % 16 / 8 * 2 + y % 2, field = y / 2;
        CHECK(s.bus.write(kRam + (colour ? field * 3 + 1 : field / 2 * 3 + field % 2 * 2) * 0x2000 + column * 8 + 7 - x % 8, 1, value));
    };
    for (unsigned y = 0; y < 16; y++)
        for (unsigned x = 0; x < 16; x++)
            put(x, y, false, y * 16 + x);
    for (unsigned y = 0; y < 8; y++)
        for (unsigned x = 0; x < 16; x++)
            put(x, y, true, (x % 2 ? 0x80 : 0) + y * 8 + x / 2);
    constexpr Addr kY = kRam + 0x1'E000, kC = kRam + 0x1'E400;
    const auto run = [&](std::uint32_t command, std::initializer_list<std::pair<Addr, std::uint32_t>> more) {
        Diagnostics diag;
        IftuConverter iftu(s.bus, diag);
        iftu.vip_memory = [](unsigned) { return kRam; };
        const std::pair<Addr, std::uint32_t> all[] = {{0x240, kVipPicture}, {0x244, 16}, {0x248, 16}, {0x280, kY}, {0x284, kC}, {0x288, kC + 0x200},
            {0x2A0, 0x10000}, {0x2A4, 16}, {0x2A8, 16}, {0x2C0, 0x10000}, {0x2C4, 0x10000}};
        for (const auto& [offset, value] : all)
            iftu.write(offset, 4, value);
        for (const auto& [offset, value] : more)
            iftu.write(offset, 4, value);
        iftu.write(0, 4, command);
        CHECK((iftu.read(0x40, 4) != 0) == !diag.stopped());
        return !diag.stopped();
    };
    const auto byte = [&](Addr at) { return s.ram->bytes()[at - kRam]; };
    for (const unsigned odd : {0u, 1u}) {
        for (Addr at = kY; at < kY + 0x800; at += 4)
            s.bus.write(at, 4, 0xEEEE'EEEE);
        CHECK(run(odd ? 13 : 5, {}));
        for (unsigned y = 0; y < 8; y++)
            for (unsigned x = 0; x < 16; x++)
                CHECK(byte(kY + y * 16 + x) == (2 * y + odd) * 16 + x);
        for (unsigned y = 0; y < 4; y++)
            for (unsigned x = 0; x < 16; x++)
                CHECK(byte(kC + y * 16 + x) == (x % 2 ? 0x80 : 0) + (2 * y + odd) * 8 + x / 2);
        CHECK(byte(kY + 8 * 16) == 0xEE && byte(kC + 4 * 16) == 0xEE);
    }
    // Two thirds as high: lines 0, 3, 6, ... of the picture, and between 1 and 2, 4 and 5, ...
    CHECK(run(5, {{0x2A8, 10}, {0x2C4, 0x18000}, {0x180, 1}}));
    for (unsigned y = 0; y < 5; y++)
        CHECK(byte(kY + y * 16) == 3 * y * 16 && byte(kY + y * 16 + 15) == 3 * y * 16 + 15);
    CHECK(run(13, {{0x2A8, 10}, {0x2C4, 0x18000}, {0x180, 1}}));
    for (unsigned y = 0; y < 5; y++)
        CHECK(byte(kY + y * 16) == (3 * y + 1) * 16 + 8 && byte(kY + y * 16 + 15) == (3 * y + 1) * 16 + 8 + 15);
    // A target higher than the field has the background below, black, and nothing of what is behind it
    CHECK(run(5, {{0x2A8, 32}, {0x180, 1}, {0x2C0, 0x10001}}) && byte(kY + 7 * 16 + 1) != 0);
    for (unsigned x = 0; x < 16; x++)
        CHECK(byte(kY + 8 * 16 + x) == 0 && byte(kY + 15 * 16 + x) == 0);
    CHECK(run(1, {}) && byte(kY + 16) == 16);
    for (const std::uint32_t command : {2u, 4u, 9u, 15u})
        CHECK(!run(command, {}));
    CHECK(!run(1, {{0x90, 1}}) && !run(5, {{0x90, 1}}));
    // Whatever the source is, and whatever is cut off of it; but no macroblocks come out
    CHECK(run(13, {{0x240, 0x20000}, {0x200, kRam}, {0x204, kRam}, {0x208, kRam}}) && byte(kY) == byte(kRam + 16) && byte(kY + 16) == byte(kRam + 48));
    CHECK(run(5, {{0x260, 3}}) && byte(kY) == 3 * 16 && byte(kY + 16) == 5 * 16);
    CHECK(!run(5, {{0x2A0, 0x8002'0000}}));
}

// What a dev kit's converter made of pictures of noise: each conversion with the registers its drivers
// give it, and the FNV-1a hash of all bytes that came out (docs/hardware/display.md).
void iftu_as_on_a_kit() {
    // Matrices of the codec driver: BT.601 and BT.709, then both with the full range
    static constexpr int kToRgb[4][11] = {{64, 514, 596, 0, 817, 596, -200, -416, 596, 1032, 0}, {64, 514, 596, 0, 917, 596, -109, -272, 596, 1081, 0},
        {0, 514, 512, 0, 717, 512, -176, -365, 512, 907, 0}, {0, 514, 512, 0, 806, 512, -95, -239, 512, 950, 0}};
    static constexpr int kFromRgb[4][11] = {{64, 514, 131, 258, 50, -76, -148, 224, 224, -188, -36}, {64, 514, 93, 314, 31, -51, -173, 224, 224, -204, -20},
        {0, 514, 153, 300, 58, -86, -169, 256, 256, -214, -41}, {0, 514, 108, 366, 36, -58, -197, 256, 256, -232, -23}};
    struct Case {
        std::uint32_t from, to;
        unsigned width, height, matrix, alpha, colours;  // colours: the register at 0x100
        std::uint64_t hash;
    };
    static constexpr Case kCases[] = {
        {0x10, 0x20000, 128, 128, 1, 255, 1, 0x3f4f16e950aabd3c}, {0x20000, 0x10, 128, 128, 1, 255, 1, 0x8274479dd9cb5847},
        {0x10, 0x20000, 128, 128, 2, 255, 1, 0x3dd5032be54a6014}, {0x20000, 0x10, 128, 128, 2, 255, 1, 0xc74835d813b2a8ec},
        {0x10, 0x20000, 128, 128, 3, 255, 1, 0x18ae52eecae88ef7}, {0x20000, 0x10, 128, 128, 3, 255, 1, 0x69eda4e5eef1b027},
        {0x10, 0x20000, 128, 128, 4, 255, 1, 0xe1f604aaf203d463}, {0x20000, 0x10, 128, 128, 4, 255, 1, 0x0195dbc7cbd91cf9},
        {0x20000, 0x10, 96, 112, 1, 255, 1, 0x1a6dedf6206a772b}, {0x20000, 0x20000, 96, 112, 1, 255, 1, 0x262b0a1468c59db8},
        {0x10, 0x20000, 96, 112, 1, 255, 1, 0x19eae1fcbcaca78b}, {0x10, 0x10, 96, 112, 1, 255, 1, 0x02e5f5612e39694d},
        {0x20000, 0x10, 64, 64, 1, 255, 1, 0x2a3d124d5cad5549}, {0x20000, 0x20000, 64, 64, 1, 255, 1, 0x9567973a4d09fe35},
        {0x10, 0x20000, 64, 64, 1, 255, 1, 0xeababbb24de0b94c}, {0x10, 0x10, 64, 64, 1, 255, 1, 0x83f096532082da10},
        {0x20000, 0x10, 160, 176, 1, 255, 1, 0xdee2333edf7f5007}, {0x20000, 0x20000, 160, 176, 1, 255, 1, 0x643fbf14a7db9274},
        {0x10, 0x20000, 160, 176, 1, 255, 1, 0xf89b8ab03dc9f518}, {0x10, 0x10, 160, 176, 1, 255, 1, 0x94f90ba08f785f2b},
        {0x20000, 0x10, 320, 80, 1, 255, 1, 0x39c47079582fe392}, {0x20000, 0x20000, 320, 80, 1, 255, 1, 0x0192f012b70328ec},
        {0x10, 0x20000, 320, 80, 1, 255, 1, 0x64e4df191fd6202b}, {0x10, 0x10, 320, 80, 1, 255, 1, 0x20af154e8517a235},
        {0x20000, 0x10, 512, 512, 1, 255, 1, 0x19eeba94435731a0}, {0x20000, 0x20000, 512, 512, 1, 255, 1, 0x9f6b37d0fd759967},
        {0x10, 0x20000, 512, 512, 1, 255, 1, 0xc5ce879ab6fccd15}, {0x10, 0x10, 512, 512, 1, 255, 1, 0x06e2c011f3b5c5f2},
        {0x20000, 0x10, 128, 64, 1, 255, 1, 0x7ea1656d5f2c1e78}, {0x20000, 0x20000, 128, 64, 1, 255, 1, 0x34d9ebdb174bfdbd},
        {0x10, 0x20000, 128, 64, 1, 255, 1, 0x0e69389c900c7767}, {0x10, 0x10, 128, 64, 1, 255, 1, 0xaeb8be68fd694380},
        {0x20000, 0x10, 256, 128, 1, 255, 1, 0x48e3d30b2a08e98e}, {0x20000, 0x20000, 256, 128, 1, 255, 1, 0xac5d5b32db162057},
        {0x10, 0x20000, 256, 128, 1, 255, 1, 0x6f732f435c08012f}, {0x10, 0x10, 256, 128, 1, 255, 1, 0x7b7fdf43ab3eee7e},
        {0x20000, 0x20000, 128, 128, 1, 255, 1, 0x2031e98128e085d9}, {0x10000, 0x20000, 128, 128, 1, 255, 1, 0x385fbdaf1d57ec55},
        {0x10000, 0x10, 96, 112, 1, 255, 1, 0xd3c561c0df287771}, {0x10, 0x10000, 96, 112, 1, 255, 1, 0x4d11a0d9fd7289c1},
        {0x10, 0x10, 128, 128, 1, 64, 1, 0x680a2b3bccf0571f}, {0x10, 0x20, 128, 128, 1, 255, 1, 0xcba20943c8d97f2b},
        {0x20000, 0x1, 128, 128, 1, 255, 1, 0xa112f0c6a3a7b7b2}, {0x10, 0x1, 96, 112, 1, 255, 1, 0x1029bf5109163241},
        {0x20000, 0x4, 128, 128, 1, 255, 1, 0xeeba0063eeb9094d}, {0x10, 0x4, 96, 112, 1, 255, 1, 0xd37668ad4a6ad36b},
        {0x20000, 0x10, 128, 128, 3, 255, 0, 0x813c5c1a4e6d5cba}, {0x20000, 0x10, 128, 128, 1, 255, 0, 0xafc341c378f1046a},
        {0x200000, 0x10, 128, 128, 3, 255, 0, 0x2825c7a13cebd234}, {0x200000, 0x10, 128, 128, 1, 255, 0, 0x755b96102443c419},
        {0x10, 0x20000, 128, 128, 3, 255, 0, 0x622605bcc3ddcd64}, {0x10, 0x200000, 128, 128, 3, 255, 0, 0x298e2fd96733baed},
        {0x20, 0x20000, 128, 128, 3, 255, 0, 0x4e01749cfda9ef12}, {0x20, 0x200000, 128, 128, 3, 255, 0, 0xf25f575527a0c22a},
    };
    constexpr unsigned kSide = 128;
    constexpr Addr kTo = kRam + 0x10'0000;
    Bus bus;
    const auto ram = std::make_shared<Ram>(0x30'0000);
    bus.map_ram(kRam, ram, 0, 0x30'0000, "ram");
    const auto planes = [](std::uint32_t format, std::uint32_t at, unsigned width, unsigned height) {
        const std::uint32_t second = at + width * height;
        return std::array{at, second, second + width / 2 * (format == 0x20'0000 ? height : height / 2)};
    };
    for (const Case& one : kCases) {
        const bool rgb = one.from < 0x100;
        for (std::uint32_t i = 0, x = rgb ? 1 : 2; i < kSide * kSide * 4; i++) {
            x = x * 1103515245 + 12345;
            ram->bytes()[i] = static_cast<std::uint8_t>(x >> 16);
        }
        Diagnostics diag;
        IftuConverter iftu(bus, diag);
        const auto reg = [&](Addr offset, std::uint32_t value) { iftu.write(offset, 4, value); };
        const auto from = planes(one.from, static_cast<std::uint32_t>(kRam), kSide, kSide), to = planes(one.to, static_cast<std::uint32_t>(kTo), one.width, one.height);
        for (unsigned i = 0; i < 3; i++)
            reg(0x200 + 4 * i, from[i]), reg(0x280 + 4 * i, to[i]);
        reg(0x240, one.from), reg(0x244, kSide), reg(0x248, kSide);
        reg(0x2A0, one.to), reg(0x2A4, one.width), reg(0x2A8, one.height);
        reg(0x2C0, (kSide << 16) / one.width), reg(0x2C4, (kSide << 16) / one.height);
        for (unsigned i = 0; i < 11; i++)
            reg((rgb ? 0x130 : 0x104) + 4 * i, static_cast<std::uint32_t>((rgb ? kFromRgb : kToRgb)[one.matrix - 1][i]) & 0xFFF);
        const bool full = one.matrix > 2;
        reg(0x15C, full ? 1023 : 943), reg(0x160, full ? 0 : 64), reg(0x164, full ? 1023 : 963), reg(0x168, full ? 0 : 64);
        reg(0x8C, one.alpha), reg(0x100, one.colours), reg(0x180, 1);
        reg(0, 1);
        CHECK(!diag.stopped());
        const std::size_t pixels = std::size_t{one.width} * one.height;
        const std::size_t size = one.to >= 0x20'0000 ? pixels * 2 : one.to >= 0x1'0000 ? pixels * 3 / 2 : pixels * (one.to < 0x10 ? 2 : 4);
        std::uint64_t hash = 0xCBF29CE484222325;
        for (std::size_t i = 0; i < size; i++)
            hash = (hash ^ ram->bytes()[kTo - kRam + i]) * 0x100'0000'01B3;
        if (hash != one.hash)
            throw TestFailure("format " + std::to_string(one.from) + " to " + std::to_string(one.to) + ", " + std::to_string(one.width) + " by " +
                              std::to_string(one.height) + ", matrix " + std::to_string(one.matrix) + ", colours " + std::to_string(one.colours) + ": not as on a kit");
    }
}

// An interlaced picture of noise as a dev kit's codec library handed it out, for one field and the other: the
// FNV-1a hashes of what came out, without the room behind its lines. The kit scales the picture with all its
// lines, and a field is every other line of the result (docs/hardware/display.md).
void iftu_fields_as_on_a_kit() {
    struct Case {
        std::uint32_t to;
        unsigned width, height;
        bool lower;
        std::uint64_t hash;
    };
    static constexpr Case kCases[] = {
        {0x10, 128, 128, false, 0xe9779cb68fcb1712}, {0x10, 128, 128, true, 0x4b8d8761f6e8947b},
        {0x20000, 128, 128, false, 0x5903441328d071ca}, {0x20000, 128, 128, true, 0xa2d12d99d7e7011a},
        {0x10, 64, 64, false, 0x91469a91205f8b86}, {0x10, 64, 64, true, 0xc01115b410a19509},
        {0x20000, 64, 64, false, 0x05e1e4e0b90c768f}, {0x20000, 64, 64, true, 0xf4abb09f78b3ceaa},
        {0x10, 80, 96, false, 0x410bcb67bde72a93}, {0x10, 80, 96, true, 0xa1405a71dc4b231b},
        {0x20000, 80, 96, false, 0x5900c227582b5983}, {0x20000, 80, 96, true, 0x21a25cc835a26045},
        {0x10, 96, 112, false, 0x215391e235973fde}, {0x10, 96, 112, true, 0x0ac5b26d7fca6ff9},
        {0x20000, 96, 112, false, 0xa77cb92d3ac9a828}, {0x20000, 96, 112, true, 0x39ff07b7a9f9b907},
        {0x10, 128, 64, false, 0x71cecb8548abd823}, {0x10, 128, 64, true, 0x7228e8db1ec8851c},
        {0x20000, 128, 64, false, 0xf447d32c5261aee7}, {0x20000, 128, 64, true, 0x2e53ef884896304e},
        {0x10, 64, 128, false, 0x006b727f2fa3c52a}, {0x10, 64, 128, true, 0x519adfe4e697b84c},
        {0x20000, 64, 128, false, 0x76c64f6534887ee3}, {0x20000, 64, 128, true, 0x6a4c73e4899112f3},
        {0x10000, 112, 80, false, 0xe90dbc9c7d5a8d4e}, {0x10000, 112, 80, true, 0x2f9944e07a32c990},
    };
    constexpr unsigned kSide = 128;
    constexpr Addr kTo = kRam + 0x10'0000;
    Bus bus;
    const auto ram = std::make_shared<Ram>(0x20'0000);
    bus.map_ram(kRam, ram, 0, 0x20'0000, "ram");
    // The VIP's own layout: 128 lines of brightness, then 64 of Cb and Cr in turn
    std::uint32_t random = 2;
    for (unsigned y = 0; y < kSide + kSide / 2; y++)
        for (unsigned x = 0; x < kSide; x++) {
            random = random * 1103515245 + 12345;
            const bool colour = y >= kSide;
            const unsigned line = colour ? y - kSide : y, field = line / 2;
            const unsigned row = colour ? field * 3 + 1 : field / 2 * 3 + field % 2 * 2, column = x / 16 * 4 + x % 16 / 8 * 2 + line % 2;
            ram->bytes()[row * 0x2000 + column * 8 + 7 - x % 8] = static_cast<std::uint8_t>((random >> 16) % 220 + 16);
        }
    for (const Case& one : kCases) {
        Diagnostics diag;
        IftuConverter iftu(bus, diag);
        iftu.vip_memory = [](unsigned) { return kRam; };
        const bool rgb = one.to == 0x10;
        const std::size_t pixels = std::size_t{one.width} * one.height / 2, size = rgb ? pixels * 4 : pixels * 3 / 2;
        static constexpr int kToRgb[] = {64, 514, 596, 0, 817, 596, -200, -416, 596, 1032, 0};
        for (unsigned i = 0; i < 11; i++)
            iftu.write(0x104 + 4 * i, 4, static_cast<std::uint32_t>(kToRgb[i]) & 0xFFF);
        const std::pair<Addr, std::uint32_t> registers[] = {{0x240, kVipPicture}, {0x244, kSide}, {0x248, kSide}, {0x280, static_cast<std::uint32_t>(kTo)},
            {0x284, static_cast<std::uint32_t>(kTo + pixels)}, {0x288, static_cast<std::uint32_t>(kTo + pixels * 5 / 4)}, {0x2A0, one.to}, {0x2A4, one.width},
            {0x2A8, one.height}, {0x2C0, (kSide << 16) / one.width}, {0x2C4, (kSide << 16) / one.height}, {0x8C, 255}, {0x100, 1}, {0x180, 1}};
        for (const auto& [offset, value] : registers)
            iftu.write(offset, 4, value);
        ram->bytes()[kTo - kRam + size] = 0xEE;
        iftu.write(0, 4, one.lower ? 13 : 5);
        CHECK(!diag.stopped() && ram->bytes()[kTo - kRam + size] == 0xEE);
        std::uint64_t hash = 0xCBF29CE484222325;
        for (std::size_t i = 0; i < size; i++)
            hash = (hash ^ ram->bytes()[kTo - kRam + i]) * 0x100'0000'01B3;
        if (hash != one.hash)
            throw TestFailure("the " + std::string(one.lower ? "lower" : "upper") + " field to format " + std::to_string(one.to) + ", " + std::to_string(one.width) +
                              " by " + std::to_string(one.height) + ": not as on a kit");
    }
}

// One colour sample for two pixels: on the first of them, or in the middle between both.
void iftu_colours() {
    Screen s;
    const auto run = [&](std::uint32_t from, std::uint32_t to, std::uint32_t on_even, std::uint32_t smooth) {
        IftuConverter iftu(s.bus, s.diag);
        set_bank(iftu, 0x200, kRam, 4, 1);
        for (unsigned i = 0; i < 3; i++)
            iftu.write(0x200 + 4 * i, 4, kRam + 0x40 * i), iftu.write(0x280 + 4 * i, 4, kRam + 0x100 + 0x40 * i);
        iftu.write(0x240, 4, from);
        iftu.write(0x2A0, 4, to);
        for (unsigned i = 0; i < 9; i += 4)
            iftu.write(0x10C + 4 * i, 4, 0x200), iftu.write(0x138 + 4 * i, 4, 0x200);
        iftu.write(0x15C, 4, 0x3FF);
        iftu.write(0x164, 4, 0x3FF);
        iftu.write(0x100, 4, on_even);
        iftu.write(0x180, 4, smooth);
        iftu.write(0, 4, 1);
        CHECK(!s.diag.stopped());
    };
    const auto green = [&](unsigned x) { return s.ram->bytes()[0x101 + 4 * x]; };
    s.ram->bytes()[0x40] = 0, s.ram->bytes()[0x41] = 0x80;
    run(0x20'0000, 0x10, 1, 1);
    CHECK(green(0) == 0 && green(1) == 0x40 && green(2) == 0x80 && green(3) == 0x80);
    run(0x20'0000, 0x10, 0, 1);
    CHECK(green(0) == 0 && green(1) == 0x20 && green(2) == 0x60 && green(3) == 0x80);
    run(0x20'0000, 0x10, 0, 0);
    CHECK(green(0) == 0 && green(1) == 0 && green(2) == 0x80 && green(3) == 0x80);
    // Back again: only the first of two, or both. Without a scale YCbCr to YCbCr stays as it is
    for (unsigned x = 0; x < 4; x++)
        s.bus.write(kRam + 4 * x, 4, std::array{0x10u, 0x21u, 0x40u, 0x51u}[x] << 8);
    run(0x10, 0x20'0000, 1, 1);
    CHECK(s.ram->bytes()[0x140] == 0x10 && s.ram->bytes()[0x141] == 0x40);
    run(0x10, 0x20'0000, 0, 1);
    CHECK(s.ram->bytes()[0x140] == 0x18 && s.ram->bytes()[0x141] == 0x48);
    s.ram->bytes()[0x40] = 0x31, s.ram->bytes()[0x41] = 0x90;
    for (const std::uint32_t on_even : {0u, 1u}) {
        run(0x20'0000, 0x20'0000, on_even, 1);
        CHECK(s.ram->bytes()[0x140] == 0x31 && s.ram->bytes()[0x141] == 0x90);
    }
}

// What is cut off, how large it becomes and where it goes.
void iftu_places() {
    Screen s;
    const auto run = [&](std::initializer_list<std::pair<Addr, std::uint32_t>> more) {
        Diagnostics diag;
        IftuConverter iftu(s.bus, diag);
        set_bank(iftu, 0x200, kRam, 4, 1);
        iftu.write(0x280, 4, kRam + 0x100);
        iftu.write(0x80, 4, 0x3FF);  // around it: red
        for (const auto& [offset, value] : more)
            iftu.write(offset, 4, value);
        for (unsigned i = 0; i < 8; i++)
            s.bus.write(kRam + 0x100 + 4 * i, 4, 0xEE);
        iftu.write(0, 4, 1);
        CHECK((iftu.read(0x40, 4) != 0) == !diag.stopped());
        return !diag.stopped();
    };
    const auto shows = [&](std::initializer_list<std::uint32_t> wanted) {
        unsigned i = 0;
        for (const std::uint32_t w : wanted)
            if (s.word(kRam + 0x100 + 4 * i++) != w)
                return false;
        return true;
    };
    for (unsigned i = 0; i < 4; i++) {
        s.bus.write(kRam + 4 * i, 4, 0x40 * i);
        s.bus.write(kRam + 0x80 + 4 * i, 4, 0x11);
    }
    CHECK(run({}) && shows({0, 0x40, 0x80, 0xC0}));
    CHECK(run({{0x268, 1}, {0x26C, 1}, {0x2C8, 1}}) && shows({0xFF, 0x40, 0x80, 0xFF}));
    CHECK(run({{0x2C8, 3}}) && shows({0xFF, 0xFF, 0xFF, 0}));
    CHECK(!run({{0x2C8, 4}}) && !run({{0x2CC, 1}}) && !run({{0x2C8, 0xFFFF'FFF0}}));
    // Smooth, the first pixel on the first; from a place further in, in parts of 256 of a pixel
    CHECK(run({{0x2A4, 8}, {0x2C0, 0x8000}, {0x180, 1}}) && shows({0, 0x20, 0x40, 0x60, 0x80, 0xA0, 0xC0, 0xC0}));
    CHECK(run({{0x2A4, 8}, {0x2C0, 0x8000}, {0x180, 1}, {0x2D0, 0x80}}) && shows({0x20, 0x40, 0x60, 0x80, 0xA0, 0xC0, 0xC0, 0xFF}));
    CHECK(run({{0x180, 1}, {0x2D0, 0x80}}) && shows({0x20, 0x60, 0xA0, 0xC0}));
    CHECK(run({{0x2D0, 0x80}}) && shows({0, 0x40, 0x80, 0xC0}));
    CHECK(run({{0x2D0, 0x100}}) && shows({0x40, 0x80, 0xC0, 0xFF}));
    CHECK(run({{0x248, 2}, {0x2D4, 0x100}, {0x254, 0x70}}) && shows({0x11, 0x11, 0x11, 0x11}));  // the second row
    CHECK(run({{0x2D4, 0x100}}) && shows({0xFF, 0xFF, 0xFF, 0xFF}));  // past the only row
    CHECK(!run({{0x2D0, 0x10000}}) && !run({{0x2D4, 0x10000}}));
    // Four times is the most, both ways; no scale at all writes nothing, but is done
    CHECK(run({{0x2C0, 0x4000}, {0x2C4, 0x40000}}) && shows({0, 0, 0, 0}));
    CHECK(!run({{0x2C0, 0x3FFF}}) && !run({{0x2C4, 0x3FFF}}) && !run({{0x2C0, 0x40001}}) && !run({{0x2C4, 0x40001}}));
    CHECK(run({{0x2C0, 0}, {0x2C4, 0}}) && shows({0xEE, 0xEE, 0xEE, 0xEE}));
    CHECK(!run({{0x2C0, 0}}) && !run({{0x2C4, 0}}));
}

// A value that no driver writes is not kept without a word; words that a driver leaves unset are.
void iftu_values() {
    Bus bus;
    constexpr std::pair<Addr, std::uint32_t> kGood[] = {{0x50, 3}, {0x58, 0x108}, {0x80, 0x3FF}, {0x88, 0x3FF}, {0x8C, 0xFF}, {0xA0, 0}, {0x100, 1}, {0x180, 1}, {0x24C, 1},
        {0x220, 0xFFFF'FFFF}, {0x224, 0xFFFF'FFFF}, {0x228, 0xFFFF'FFFF}, {0x208, 0xFFFF'FFFF}, {0x10C, 0xFFFF'FE00}};
    constexpr std::pair<Addr, std::uint32_t> kBad[] = {{0x50, 4}, {0x58, 0x109}, {0x80, 0x400}, {0x84, 0x400}, {0x88, 0x400}, {0x8C, 0x100}, {0x90, 2}, {0xA0, 2}, {0x100, 2}, {0x180, 2}, {0x24C, 2}};
    constexpr std::pair<Addr, std::uint32_t> kGoodHead[] = {{0x2000, 1}, {0x2004, 0x15}, {0x2010, 1}, {0x2014, 0}, {0x2018, 1}, {0x201C, 0}, {0x2020, 0x80}, {0x134C, 1}, {0x8C, 0}, {0x108C, 0x7F}, {0x10A0, 1}};
    constexpr std::pair<Addr, std::uint32_t> kBadHead[] = {{0x90, 1}, {0x1090, 1}, {0x2000, 2}, {0x2004, 2}, {0x2004, 8}, {0x2010, 2}, {0x2014, 1}, {0x2018, 2}, {0x201C, 1}, {0x134C, 2}, {0x8C, 0x7F}, {0xA0, 1}};  // the driver makes only plane B transparent
    const auto stops = [&](bool head, const std::pair<Addr, std::uint32_t>& what) {
        Diagnostics diag;
        IftuHead planes(1, bus, diag);
        IftuConverter converter(bus, diag);
        Device& device = head ? static_cast<Device&>(planes) : converter;
        device.write(what.first, 4, what.second);
        CHECK(diag.stopped() || device.read(what.first, 4) == what.second);
        return diag.stopped();
    };
    for (const auto& one : kGood)
        CHECK(!stops(false, one) && !stops(true, one) && !stops(true, {one.first + 0x1000, one.second}));
    for (const auto& one : kBad)
        CHECK(stops(false, one) && stops(true, one) && stops(true, {one.first + 0x1000, one.second}));
    for (const auto& one : kGoodHead)
        CHECK(!stops(true, one));
    for (const auto& one : kBadHead)
        CHECK(stops(true, one));
    CHECK(!stops(false, {0x8C, 0x7F}) && stops(false, {0xA0, 1}));  // one alpha for all the converter writes
    CHECK(!stops(false, {0x90, 1}));  // the converter keeps it, and stops when it is started
}

void dsi_timing() {
    Diagnostics diag;
    Scheduler scheduler;
    Dsi dsi(0, 100, diag, scheduler, [&] { return scheduler.now(); });
    std::vector<std::pair<Picoseconds, bool>> line;
    std::vector<Picoseconds> fetched;
    dsi.on_interrupt = [&](bool level) { line.emplace_back(scheduler.now(), level); };
    dsi.on_fetch = [&] { fetched.push_back(scheduler.now()); };
    dsi.write(0x08, 4, 20);              // counts of a line
    dsi.write(0x0C, 4, 10);              // lines
    dsi.write(0x1C, 4, 2u << 16 | 9);    // the ones that show are between these
    dsi.write(0x40, 4, 2);               // where the picture is fetched
    dsi.write(0x5C, 4, 1u << 16 | 1);    // where the field starts
    dsi.write(0x54, 4, 2);
    dsi.write(0x00, 4, 1);
    CHECK(dsi.running() && !dsi.scanning());
    scheduler.advance(2'500);
    CHECK((line == std::vector<std::pair<Picoseconds, bool>>{{0, true}}) && fetched == std::vector<Picoseconds>{2'000} && dsi.scanning());
    CHECK(dsi.read(0x50, 4) == 2 && (dsi.read(0x4C, 4) & 0x7FFF'FFFF) == (2u << 16 | 6));
    dsi.write(0x50, 4, 2);
    CHECK(line.size() == 2);
    scheduler.advance(20'000);
    CHECK(line.size() == 3 && line[2].first == 20'000 && fetched.back() == 22'000);
    dsi.write(0x00, 4, 0);
    scheduler.advance(100'000);
    CHECK(!dsi.running() && fetched.size() == 2 && dsi.read(0x4C, 4) == 0 && !diag.stopped());
    // The program that blanks the link, as it says when it is done
    dsi.write(0x500, 4, 0x1800'0001);
    dsi.write(0x508, 4, 1);
    CHECK(dsi.read(0x414, 4) == 1u << 24);
    dsi.write(0x50C, 4, 1u << 24);
    CHECK(dsi.read(0x414, 4) == 0 && !diag.stopped());
    Dsi nothing(1, 0, diag, scheduler, [&] { return scheduler.now(); });
    nothing.write(0x00, 4, 1);
    CHECK(diag.stopped());
}

}  // namespace

void register_display_tests(std::map<std::string, std::function<void()>>& tests) {
    tests["png_layout"] = png_layout;
    tests["picture_formats"] = picture_formats;
    tests["picture_from_the_vip"] = picture_from_the_vip;
    tests["picture_by_macroblocks"] = picture_by_macroblocks;
    tests["iftu_planes"] = iftu_planes;
    tests["iftu_quick_planes"] = iftu_quick_planes;
    tests["iftu_mixes"] = iftu_mixes;
    tests["iftu_inverted"] = iftu_inverted;
    tests["iftu_converts"] = iftu_converts;
    tests["iftu_matrices"] = iftu_matrices;
    tests["iftu_kinds"] = iftu_kinds;
    tests["iftu_fields"] = iftu_fields;
    tests["picture_rearranged"] = picture_rearranged;
    tests["iftu_glance"] = iftu_glance;
    tests["iftu_places"] = iftu_places;
    tests["iftu_colours"] = iftu_colours;
    tests["iftu_as_on_a_kit"] = iftu_as_on_a_kit;
    tests["iftu_fields_as_on_a_kit"] = iftu_fields_as_on_a_kit;
    tests["iftu_values"] = iftu_values;
    tests["dsi_timing"] = dsi_timing;
}
