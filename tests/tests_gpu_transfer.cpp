// The GPU's 2D engine: copies, fills and halvings, with the words as libgxm makes them.
#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#include "hw/gpu/gpu_memory.h"
#include "hw/gpu/gpu_queues.h"
#include "hw/gpu/sgx.h"
#include "hw/gpu/transfer.h"
#include "test_util.h"

using namespace vitaemu;

namespace {
using Words = std::vector<std::uint32_t>;
using Data = std::vector<std::uint8_t>;

constexpr Addr kDram = 0x4000'0000;
constexpr std::uint32_t kGpu = 0x6000'0000;  // where the GPU sees the memory from kData on
constexpr std::uint32_t kEnd = 0x8000'0000;  // the driver puts it after the library's words
constexpr Addr kData = kDram + 0x10'0000, kDirectory = kDram, kTable = kDram + 0x1000;

struct Plane {  // memory that the GPU sees: 4 MiB from kGpu
    Bus bus;
    std::shared_ptr<Ram> ram = std::make_shared<Ram>(0x50'0000);
    std::uint32_t free = kGpu + 0x2'0000;

    Plane() {
        bus.map_ram(kDram, ram, 0, 0x50'0000, "dram");
        bus.write(kDirectory + 4 * (kGpu >> 22), 4, kTable | 1);
        for (Addr n = 0; n < 1024; n++)
            bus.write(kTable + 4 * n, 4, (kData + n * 0x1000) | 1);
    }
    GpuMemory memory() { return GpuMemory(bus, kDirectory); }
    void run(Words words) {
        words.push_back(kEnd);
        run_just(words);
    }
    void run_just(const Words& words) {
        GpuView view(bus, kDirectory);
        transfer(view, words);
    }
    void set(std::uint32_t at, const Data& data) { memory().write(at, data.data(), data.size()); }
    Data get(std::uint32_t at, std::size_t size) {
        Data out(size);
        memory().read(at, out.data(), size);
        return out;
    }
    std::uint32_t put(const Words& words, std::uint32_t align = 16) {
        free = (free + align - 1) & ~(align - 1);
        const std::uint32_t at = free;
        memory().write(at, words.data(), words.size() * 4);
        free += static_cast<std::uint32_t>(words.size()) * 4;
        return at;
    }
};

// The words of the three calls, from what each field means.
enum : std::uint32_t { U8, U4444, U1555, U565, U8U8, U888, U8888, VYUY, YVYU, UYVY, YUYV, U2101010 = 13, RAW16 = 15, RAW32 = 17, RAW64, RAW128 };
constexpr std::uint32_t kLinear = 0, kTiled = 0x0040'0000, kSwizzled = 0x0080'0000;
constexpr std::uint32_t kFormats[] = {U8, U4444, U1555, U565, U8U8, U888, U8888, VYUY, YVYU, UYVY, YUYV, U2101010, RAW16, RAW32, RAW64, RAW128};
constexpr std::uint32_t kColours[] = {U8, U4444, U1555, U565, U8U8, U888, U8888, U2101010};
unsigned bytes_of(std::uint32_t format) {  // of a pixel
    switch (format) {
    case U8:
        return 1;
    case U888:
        return 3;
    case U8888:
    case U2101010:
    case RAW32:
        return 4;
    case RAW64:
        return 8;
    case RAW128:
        return 16;
    default:
        return 2;
    }
}

struct Side {
    std::uint32_t format, at;
    int stride;
    unsigned x = 0, y = 0;
    std::uint32_t layout = kLinear;
};
std::uint32_t surface(const Side& s) { return s.layout | s.format << 16 | (static_cast<std::uint32_t>(s.stride) & 0xFFFF); }
std::uint32_t pair(unsigned across, unsigned down) { return across << 13 | down; }

Words copy(const Side& from, const Side& to, unsigned w, unsigned h) {
    return {0x4000'0000 | surface(from), from.at, 0x1000'0000 | pair(from.x, from.y), pair(w, h),
            0x5000'0000 | surface(to), to.at, 0x6000'0000, pair(to.x, to.y), pair(w, h)};
}
Words keyed(const Side& from, const Side& to, unsigned w, unsigned h, std::uint32_t value, std::uint32_t mask, bool pass) {
    Words words{2, value, mask};
    const Words rest = copy(from, to, w, h);
    words.insert(words.end(), rest.begin(), rest.end());
    words[9] = pass ? 0x6000'0120 : 0x6000'0020;
    return words;
}
Words halving(const Side& from, const Side& to, unsigned w, unsigned h) {
    Words words = copy(from, to, w, h);
    words[6] = 0x6000'0080;
    words[8] = pair(w / 2, h / 2);
    return words;
}
Words filling(std::uint32_t colour, const Side& to, unsigned w, unsigned h) {
    return {0x4000'0000 | surface(to), to.at, 0x5000'0000 | surface(to), to.at, 0x6000'0010, colour, pair(to.x, to.y), pair(w, h)};
}

Data pattern(std::size_t size, unsigned from = 1) {
    Data data(size);
    for (std::size_t n = 0; n < size; n++)
        data[n] = static_cast<std::uint8_t>((n + from) * 37 + (n + from) / 251);
    return data;
}
Data bytes_of_words(const Words& words, unsigned bytes) {
    Data out;
    for (const std::uint32_t w : words)
        for (unsigned n = 0; n < bytes; n++)
            out.push_back(static_cast<std::uint8_t>(w >> (8 * n)));
    return out;
}

constexpr std::uint32_t kSrc = kGpu + 0x10'0000, kDst = kGpu + 0x20'0000;

// Rectangles, strides of both signs, pages' ends and overlap.
void gpu_transfer_copy() {
    Plane p;
    // 5 x 3 pixels from (3, 2) to (1, 1); the source crosses a page
    const std::uint32_t source = kSrc + 0x1000 - 100;
    p.set(source, pattern(64 * 8));
    p.set(kDst, Data(48 * 8, 0xEE));
    p.run(copy({U8888, source, 64, 3, 2}, {U8888, kDst, 48, 1, 1}, 5, 3));
    Data expected(48 * 8, 0xEE);
    for (unsigned y = 0; y < 3; y++) {
        const Data row = p.get(source + (2 + y) * 64 + 3 * 4, 20);
        std::copy(row.begin(), row.end(), expected.begin() + (1 + y) * 48 + 4);
    }
    CHECK(p.get(kDst, 48 * 8) == expected);

    // Upwards on either side: row y is at address + y * stride
    p.set(kSrc, pattern(16 * 4));
    for (const bool source_up : {true, false}) {
        p.set(kDst, Data(16 * 4, 0));
        p.run(copy({U8888, source_up ? kSrc + 48 : kSrc, source_up ? -16 : 16}, {U8888, source_up ? kDst : kDst + 48, source_up ? 16 : -16}, 4, 4));
        for (unsigned y = 0; y < 4; y++)
            CHECK(p.get(kDst + y * 16, 16) == p.get(kSrc + (3 - y) * 16, 16));
    }
    // With the offset in the direction of the stride: row 1 of an upward surface is one below
    p.run(copy({U8888, kSrc + 48, -16, 0, 1}, {U8888, kDst, 16}, 4, 1));
    CHECK(p.get(kDst, 16) == p.get(kSrc + 32, 16));

    // Overlapping: a small source is read whole first, so both ways keep what was there
    const Data before = pattern(32 * 8);
    p.set(kSrc, before);
    p.run(copy({U8888, kSrc, 32}, {U8888, kSrc, 32, 1, 2}, 6, 5));
    for (unsigned y = 0; y < 5; y++)
        CHECK(p.get(kSrc + (y + 2) * 32 + 4, 24) == Data(before.begin() + y * 32, before.begin() + y * 32 + 24));
    p.set(kSrc, before);
    p.run(copy({U8888, kSrc, 32, 1, 2}, {U8888, kSrc, 32}, 6, 5));
    for (unsigned y = 0; y < 5; y++)
        CHECK(p.get(kSrc + y * 32, 24) == Data(before.begin() + (y + 2) * 32 + 4, before.begin() + (y + 2) * 32 + 28));
    // Over itself, the other way up
    p.set(kSrc, before);
    p.run(copy({U8888, kSrc, 32}, {U8888, kSrc + 7 * 32, -32}, 8, 8));
    for (unsigned y = 0; y < 8; y++)
        CHECK(p.get(kSrc + y * 32, 32) == Data(before.begin() + (7 - y) * 32, before.begin() + (7 - y) * 32 + 32));

    // The engine reads some 480 pixels ahead of what it writes: onto rows further down than that, what
    // it wrote itself comes round again, by any of the ways that a pixel is made
    for (const auto& [w, down, again] : {std::tuple{128u, 3u, false}, {128u, 10u, true}, {32u, 8u, false}, {32u, 16u, true}, {16u, 16u, false}, {16u, 32u, true}})
        for (const bool key : {false, true}) {  // one that takes every pixel
            const Side here{U8888, kSrc, 512}, there{U8888, kSrc, 512, 0, down};
            const Data was = pattern(512 * 104);
            p.set(kSrc, was);
            p.run(key ? keyed(here, there, w, 64, 0, 0, true) : copy(here, there, w, 64));
            for (unsigned y = 0; y < 64; y++) {
                const unsigned from = again ? y % down : y;
                CHECK(p.get(kSrc + (y + down) * 512, w * 4) == Data(was.begin() + from * 512, was.begin() + from * 512 + w * 4));
            }
        }

    // The places furthest out that the library takes, and the largest rectangle
    p.set(kSrc, pattern(16));
    p.run(copy({U8, kSrc, 16}, {U8, kDst, 16, 8190, 8190}, 1, 1));
    CHECK(p.get(kDst + 8190 * 16 + 8190, 1) == p.get(kSrc, 1));
    p.set(kSrc + 8190 * 16 + 8190, {0x42});  // x reaches into the top byte of the position's word
    p.run(copy({U8, kSrc, 16, 8190, 8190}, {U8, kDst, 16}, 1, 1));
    CHECK(p.get(kDst, 1) == Data{0x42});
    p.set(kSrc, pattern(16));
    p.set(kSrc, pattern(1024 * 1024));
    p.run(copy({U8, kSrc, 1024}, {U8, kDst, 1024}, 1024, 1024));
    CHECK(p.get(kDst, 1024 * 1024) == pattern(1024 * 1024));
}

// What a pixel of a format looks like with red, green, blue and alpha of 8 bits each.
struct Sample {
    std::uint32_t format, raw, rgba;
};
constexpr Sample kSamples[] = {
    {U8, 0x5A, 0x0000'005A},                                  // one or two channels: no alpha
    {U4444, 0x4321, 0x4433'2211},                             // each digit twice
    {U1555, 0x8000 | 21 << 10 | 10 << 5 | 3, 0xFFAD'5218},    // 3 -> 0x18, 10 -> 0x52, 21 -> 0xAD
    {U1555, 21 << 10 | 10 << 5 | 3, 0x00AD'5218},
    {U565, 21 << 11 | 33 << 5 | 3, 0xFFAD'8618},              // green: 33 -> 0x86
    {U8U8, 0xA1B2, 0x0000'A1B2},
    {U888, 0x0C'BA'98, 0xFF0C'BA98},
    {U8888, 0x8765'4321, 0x8765'4321},
    {U2101010, 2u << 30 | 0x3FFu << 20 | 0x201u << 10 | 0x0AAu, 0x02FF'802A},  // the top bits; alpha 2 stays 2
};
// And what a format makes of them: the top bits of each.
std::uint32_t made(std::uint32_t format, std::uint32_t rgba) {
    const std::uint32_t r = rgba & 255, g = rgba >> 8 & 255, b = rgba >> 16 & 255, a = rgba >> 24;
    const auto ten = [](std::uint32_t v) { return v << 2 | v >> 6; };
    switch (format) {
    case U8:
        return r;
    case U4444:
        return r >> 4 | g >> 4 << 4 | b >> 4 << 8 | a >> 4 << 12;
    case U1555:
        return r >> 3 | g >> 3 << 5 | b >> 3 << 10 | a >> 7 << 15;
    case U565:
        return r >> 3 | g >> 2 << 5 | b >> 3 << 11;
    case U8U8:
        return r | g << 8;
    case U888:
        return rgba & 0xFF'FFFF;
    case U8888:
        return rgba;
    default:
        return ten(r) | ten(g) << 10 | ten(b) << 20 | a >> 6 << 30;
    }
}

void gpu_transfer_formats() {
    Plane p;
    // Every format to itself: the bytes as they are
    for (const std::uint32_t format : kFormats) {
        const unsigned bytes = bytes_of(format);
        const int stride = static_cast<int>((8 * bytes + 3) / 4 * 4);
        p.set(kSrc, pattern(stride * 2, format));
        p.set(kDst, Data(stride * 2 + 16, 0x11));
        p.run(copy({format, kSrc, stride}, {format, kDst, stride}, 8, 2));
        for (unsigned y = 0; y < 2; y++)
            CHECK(p.get(kDst + y * stride, 8 * bytes) == p.get(kSrc + y * stride, 8 * bytes));
        CHECK(p.get(kDst + 2 * stride, 16) == Data(16, 0x11));
    }
    // Every colour format to every other
    for (const Sample& s : kSamples)
        for (const std::uint32_t format : kColours) {
            const unsigned in = bytes_of(s.format), out = bytes_of(format);
            p.set(kSrc, bytes_of_words({s.raw, s.raw}, in));
            p.set(kDst, Data(32, 0));
            p.run(copy({s.format, kSrc, static_cast<int>(2 * in)}, {format, kDst, static_cast<int>(2 * out)}, 2, 1));
            const std::uint32_t expected = format == s.format ? s.raw : made(format, s.rgba);
            const Data got = p.get(kDst, 2 * out + 1);
            Data want = bytes_of_words({expected, expected}, out);
            want.push_back(0);
            CHECK(got == want);
        }
}

// The bytes of a pair of pixels, in the order in which they lie.
struct Pair {
    std::uint8_t y0, u, y1, v;
};
Data laid(std::uint32_t format, const Pair& c) {
    switch (format) {
    case VYUY:
        return {c.y0, c.u, c.y1, c.v};
    case YVYU:
        return {c.u, c.y0, c.v, c.y1};
    case UYVY:
        return {c.y0, c.v, c.y1, c.u};
    default:  // YUYV
        return {c.v, c.y0, c.u, c.y1};
    }
}

void gpu_transfer_yuv() {
    Plane p;
    const Pair first{10, 20, 30, 40}, second{50, 60, 70, 80};
    for (const std::uint32_t from : {VYUY, YVYU, UYVY, YUYV})
        for (const std::uint32_t to : {VYUY, YVYU, UYVY, YUYV}) {
            Data source = laid(from, first), expected = laid(to, first);
            const Data more = laid(from, second), more_expected = laid(to, second);
            source.insert(source.end(), more.begin(), more.end());
            expected.insert(expected.end(), more_expected.begin(), more_expected.end());
            p.set(kSrc, source);
            p.set(kDst, Data(16, 0));
            p.run(copy({from, kSrc, 8}, {to, kDst, 8}, 4, 1));
            CHECK(p.get(kDst, 8) == expected && p.get(kDst + 8, 8) == Data(8, 0));
        }
    // A pair from the middle to the middle
    p.set(kSrc, {1, 2, 3, 4, 5, 6, 7, 8});
    p.set(kDst, Data(16, 0));
    p.run(copy({VYUY, kSrc, 8, 2}, {VYUY, kDst, 8, 2, 1}, 2, 1));
    CHECK((p.get(kDst, 16) == Data{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 5, 6, 7, 8}));
    // A fill is given alpha, Y, Cb and Cr from the top
    for (const std::uint32_t format : {VYUY, YVYU, UYVY, YUYV}) {
        p.set(kDst, Data(24, 0x11));
        p.run(filling(0x99'40'50'60, {format, kDst, 12, 2}, 4, 2));
        Data expected(24, 0x11);
        const Data one = laid(format, {0x40, 0x50, 0x40, 0x60});
        for (const unsigned at : {4u, 8u, 16u, 20u})
            std::copy(one.begin(), one.end(), expected.begin() + at);
        CHECK(p.get(kDst, 24) == expected);
    }
}

// Where the pixel (x, y) of a surface of 32 x 64, tiled, or 8 x 4 and 4 x 16, swizzled, is.
unsigned tiled_index(unsigned x, unsigned y, unsigned width) { return (y / 32 * (width / 32) + x / 32) * 1024 + y % 32 * 32 + x % 32; }
unsigned wide_index(unsigned x, unsigned y) {  // 8 x 4: y0 x0 y1 x1 x2
    return (y & 1) | (x & 1) << 1 | (y & 2) << 1 | (x & 2) << 2 | (x & 4) << 2;
}
unsigned high_index(unsigned x, unsigned y) {  // 4 x 16: y0 x0 y1 x1 y2 y3
    return (y & 1) | (x & 1) << 1 | (y & 2) << 1 | (x & 2) << 2 | (y & 12) << 2;
}

void gpu_transfer_layouts() {
    Plane p;
    for (const std::uint32_t format : {U8, U888, U8888, VYUY}) {
        const unsigned bytes = bytes_of(format), w = 64, h = 64;
        const int stride = static_cast<int>(w * bytes);
        const Data source = pattern(w * h * bytes, format);
        p.set(kSrc, source);
        // Linear to tiled, then back through a second tiled surface
        p.run(copy({format, kSrc, stride}, {format, kDst, stride, 0, 0, kTiled}, w, h));
        for (const auto& [x, y] : {std::pair{0u, 0u}, {2u, 1u}, {32u, 0u}, {34u, 1u}, {0u, 32u}, {62u, 63u}})
            CHECK(p.get(kDst + tiled_index(x, y, w) * bytes, 2 * bytes) == Data(source.begin() + (y * w + x) * bytes, source.begin() + (y * w + x + 2) * bytes));
        p.run(copy({format, kDst, stride, 0, 0, kTiled}, {format, kDst + 0x1'0000, stride, 0, 0, kTiled}, w, h));
        p.run(copy({format, kDst + 0x1'0000, stride, 0, 0, kTiled}, {format, kDst + 0x2'0000, stride}, w, h));
        CHECK(p.get(kDst + 0x2'0000, w * h * bytes) == source);
        // From a part of a linear surface, the other way up
        p.run(copy({format, kSrc + 31 * stride, -stride}, {format, kDst, static_cast<int>(32 * bytes), 0, 0, kTiled}, 32, 32));
        CHECK(p.get(kDst + tiled_index(0, 0, 32) * bytes, 2 * bytes) == Data(source.begin() + 31 * stride, source.begin() + 31 * stride + 2 * bytes));
    }
    for (const std::uint32_t format : {U8, U565, U888, U8888, RAW64, RAW128})
        for (const bool wide : {true, false}) {
            const unsigned bytes = bytes_of(format), w = wide ? 8 : 4, h = wide ? 4 : 16;
            const int stride = static_cast<int>(w * bytes);
            const Data source = pattern(w * h * bytes, format);
            p.set(kSrc, source);
            p.run(copy({format, kSrc, stride}, {format, kDst, stride, 0, 0, kSwizzled}, w, h));
            for (unsigned y = 0; y < h; y++)
                for (unsigned x = 0; x < w; x++)
                    CHECK(p.get(kDst + (wide ? wide_index(x, y) : high_index(x, y)) * bytes, bytes) ==
                          Data(source.begin() + (y * w + x) * bytes, source.begin() + (y * w + x + 1) * bytes));
            p.run(copy({format, kDst, stride, 0, 0, kSwizzled}, {format, kDst + 0x1'0000, stride}, w, h));
            CHECK(p.get(kDst + 0x1'0000, w * h * bytes) == source);
        }
    // A conversion on the way into a tiled surface
    p.set(kSrc, bytes_of_words(Words(32 * 32, 0x8765'4321), 4));
    p.run(copy({U8888, kSrc, 128}, {U565, kDst, 64, 0, 0, kTiled}, 32, 32));
    CHECK(p.get(kDst, 2048) == bytes_of_words(Words(1024, made(U565, 0x8765'4321)), 2));
}

void gpu_transfer_key() {
    Plane p;
    const auto run = [&](std::uint32_t from, std::uint32_t to, const Words& pixels, std::uint32_t value, std::uint32_t mask, bool pass) {
        const unsigned in = bytes_of(from), out = bytes_of(to), n = static_cast<unsigned>(pixels.size());
        p.set(kSrc, bytes_of_words(pixels, in));
        p.set(kDst, Data(n * out, 0));
        p.run(keyed({from, kSrc, static_cast<int>(n * in)}, {to, kDst, static_cast<int>(n * out)}, n, 1, value, mask, pass));
        return p.get(kDst, n * out);
    };
    // What matches is passed, or left out; bits outside the mask do not count
    const Words pixels{0x1122'3344, 0x5522'3344, 0x1122'3345, 0x9922'3344};
    CHECK(run(U8888, U8888, pixels, 0x0022'3344, 0x00FF'FFFF, true) == bytes_of_words({pixels[0], pixels[1], 0, pixels[3]}, 4));
    CHECK(run(U8888, U8888, pixels, 0x0022'3344, 0x00FF'FFFF, false) == bytes_of_words({0, 0, pixels[2], 0}, 4));
    // Those of the value as little as those of the pixel
    CHECK(run(U8888, U8888, pixels, 0x7722'3344, 0x00FF'FFFF, true) == bytes_of_words({pixels[0], pixels[1], 0, pixels[3]}, 4));
    // The source widened to 8 bits is what is compared, and what is written is converted
    const std::uint32_t five = 21 << 11 | 33 << 5 | 3;  // 0xFFAD8618 widened
    CHECK(run(U565, U565, {five, 0}, 0xFFAD'8618, 0xFFFF'FFFF, true) == bytes_of_words({five, 0}, 2));
    CHECK(run(U565, U8888, {five, 0}, 0xFFAD'8618, 0xFFFF'FFFF, false) == bytes_of_words({0, 0xFF00'0000}, 4));
    CHECK(run(U8888, U1555, {0x8765'4321, 0}, 0x8765'4321, 0xFFFF'FFFF, true) == bytes_of_words({made(U1555, 0x8765'4321), 0}, 2));
    // With 10 bits on both sides the pixel as it is
    const std::uint32_t ten = 2u << 30 | 0x155u << 20 | 0x2AAu << 10 | 0x3FFu;
    CHECK(run(U2101010, U2101010, {ten, ten ^ 1}, ten, 0xFFFF'FFFF, true) == bytes_of_words({ten, 0}, 4));
    // Y, Cb and Cr: the pair as the destination has it
    Data source = laid(VYUY, {1, 2, 3, 4});
    const Data more = laid(VYUY, {5, 6, 7, 8});
    source.insert(source.end(), more.begin(), more.end());
    const Data second = laid(YUYV, {5, 6, 7, 8});
    const std::uint32_t value = second[0] | second[1] << 8 | second[2] << 16 | static_cast<std::uint32_t>(second[3]) << 24;
    for (const bool pass : {true, false}) {
        p.set(kSrc, source);
        p.set(kDst, Data(8, 0));
        p.run(keyed({VYUY, kSrc, 8}, {YUYV, kDst, 8}, 4, 1, value, 0xFFFF'FFFF, pass));
        const Data first = laid(YUYV, {1, 2, 3, 4});
        Data expected(8, 0);
        const Data& kept = pass ? second : first;
        std::copy(kept.begin(), kept.end(), expected.begin() + (pass ? 4 : 0));
        CHECK(p.get(kDst, 8) == expected);
    }
}

void gpu_transfer_fill() {
    Plane p;
    for (const std::uint32_t format : kColours) {
        const std::uint32_t colour = 0x8765'4321;
        const unsigned bytes = bytes_of(format);
        const int stride = static_cast<int>((8 * bytes + 3) / 4 * 4);
        for (const bool up : {false, true}) {
            p.set(kDst, Data(stride * 5, 0x11));
            const std::uint32_t at = up ? kDst + 4 * stride : kDst;
            p.run(filling(colour, {format, at, up ? -stride : stride, 2, 1}, 3, 2));
            Data expected(stride * 5, 0x11);
            const Data pixel = bytes_of_words({format == U2101010 ? colour : made(format, colour)}, bytes);
            for (const unsigned y : {1u, 2u})
                for (const unsigned x : {2u, 3u, 4u})
                    std::copy(pixel.begin(), pixel.end(), expected.begin() + (up ? 4 - y : y) * stride + x * bytes);
            CHECK(p.get(kDst, stride * 5) == expected);
        }
    }
    // The furthest place and the largest size
    p.run(filling(0x8765'4321, {U8888, kDst, 16, 8190, 8190}, 1, 1));
    CHECK(p.get(kDst + 8190 * 16 + 8190 * 4, 4) == bytes_of_words({0x8765'4321}, 4));
    p.run(filling(0x5A, {U8, kDst, 1024}, 1024, 1024));
    CHECK(p.get(kDst, 1024 * 1024) == Data(1024 * 1024, 0x5A));
}

void gpu_transfer_halve() {
    Plane p;
    // Each channel by itself: the means of pairs across, then of two of those, cut down both
    // times. Two pixels by four to one by two
    p.set(kSrc, {0, 1, 1, 1, 1, 0, 1, 2,  //
                 0, 0, 0, 0, 0, 0, 0, 0,  //
                 9, 9, 9, 9, 9, 9, 9, 9,  //
                 6, 6, 6, 6, 6, 6, 6, 6});
    p.set(kDst, Data(16, 0x11));
    p.run(halving({U8888, kSrc, 8}, {U8888, kDst, 8}, 2, 4));
    CHECK((p.get(kDst, 16) == Data{0, 0, 0, 0, 0x11, 0x11, 0x11, 0x11, 7, 7, 7, 7, 0x11, 0x11, 0x11, 0x11}));
    p.set(kSrc, {1, 2, 253, 255, 1, 3, 254, 255});
    p.run(halving({U8, kSrc, 4}, {U8, kDst, 1}, 2, 2));
    CHECK(p.get(kDst, 1) == Data{1});  // 1.5 and 2 are 1 and 2
    p.run(halving({U8, kSrc + 2, 4}, {U8, kDst, 1}, 2, 2));
    CHECK(p.get(kDst, 1) == Data{254});  // 254.25
    // From part of a surface to part of one, upwards, 16 wide, over a change of format
    Words pixels(20 * 4, 0);
    for (unsigned n = 0; n < pixels.size(); n++)
        pixels[n] = (n % 20) / 2 % 2 ? 0x8765'4321 : 0x1032'5476;
    p.set(kSrc, bytes_of_words(pixels, 4));
    p.set(kDst, Data(64 * 4, 0));
    p.run(halving({U8888, kSrc, 80, 2, 1}, {U565, kDst + 3 * 64, -64, 3, 1}, 16, 2));
    Data row(64, 0);
    for (unsigned x = 0; x < 8; x++) {
        const Data one = bytes_of_words({made(U565, x % 2 ? 0x1032'5476 : 0x8765'4321)}, 2);
        std::copy(one.begin(), one.end(), row.begin() + (3 + x) * 2);
    }
    CHECK(p.get(kDst + 2 * 64, 64) == row && p.get(kDst + 3 * 64, 64) == Data(64, 0) && p.get(kDst, 128) == Data(128, 0));
    p.set(kSrc, {0, 1, 2, 2, 1, 2, 1, 2});
    p.run(halving({U8, kSrc, 4}, {U8, kDst, 1}, 2, 2));
    CHECK(p.get(kDst, 1) == Data{0});  // 0.5 and 1.5 are 0 and 1: not 6 / 4
    // Five bits: widened first, the means of those, then cut
    p.set(kSrc, bytes_of_words({1, 2, 2, 2}, 2));  // red 8, 16, 16, 16 -> 12, 16 -> 14
    p.run(halving({U565, kSrc, 4}, {U8888, kDst, 4}, 2, 2));
    CHECK((p.get(kDst, 4) == Data{14, 0, 0, 255}));
    // Ten bits on both sides keep them all
    p.set(kSrc, bytes_of_words({1, 2, 3, 3u << 30 | 3}, 4));
    p.run(halving({U2101010, kSrc, 8}, {U2101010, kDst, 4}, 2, 2));
    CHECK(p.get(kDst, 4) == bytes_of_words({2}, 4));  // red 1 and 3, alpha 0 and 1
    // And for the means if only the source has them: 3 and 5 are 4, which is 1 of 255 (0 and 1 would be 0)
    p.set(kSrc, bytes_of_words({3u << 30 | 3, 3u << 30 | 5, 3u << 30 | 3, 3u << 30 | 5}, 4));
    p.run(halving({U2101010, kSrc, 8}, {U8888, kDst, 4}, 2, 2));
    CHECK((p.get(kDst, 4) == Data{1, 0, 0, 3}));
    // Over itself
    const Data before = pattern(16 * 4);
    p.set(kSrc, before);
    p.run(halving({U8, kSrc, 16}, {U8, kSrc, 16}, 16, 4));
    for (unsigned y = 0; y < 2; y++)
        for (unsigned x = 0; x < 8; x++) {
            const unsigned at = 32 * y + 2 * x;
            CHECK(p.get(kSrc + 16 * y + x, 1)[0] == ((before[at] + before[at + 1]) / 2 + (before[at + 16] + before[at + 17]) / 2) / 2);
        }
}

void gpu_transfer_unknown() {
    Plane p;
    const Side from{U8888, kSrc, 256}, to{U8888, kDst, 256};
    const auto stops = [&](Words words) { return throws<GpuUnknown>([&] { p.run(words); }); };
    const auto with = [](Words words, unsigned at, std::uint32_t value) {
        words[at] = value;
        return words;
    };
    const Words plain = copy(from, to, 32, 32), key = keyed(from, to, 32, 32, 0, 0, true);
    const Words half = halving(from, to, 32, 32), full = filling(0, to, 32, 32);
    CHECK(!stops(plain) && !stops(key) && !stops(half) && !stops(full));
    CHECK(stops({}) && stops({2}) && stops(Words(plain.begin(), plain.end() - 1)));
    Words longer = plain;
    longer.push_back(0);
    CHECK(stops(longer));
    longer = full;
    longer.push_back(0);
    CHECK(stops(longer));
    // No end, or two
    CHECK(throws<GpuUnknown>([&] { p.run_just({}); }) && throws<GpuUnknown>([&] { p.run_just(plain); }) && throws<GpuUnknown>([&] { p.run_just(full); }));
    longer = plain;
    longer.push_back(kEnd);
    CHECK(stops(longer));
    // Control words
    for (const std::uint32_t control : {0x6000'0001u, 0x6000'0040u, 0x6000'0100u, 0x6000'0200u, 0x6000'1000u, 0x6100'0000u, 0x7000'0000u, 0u})
        CHECK(stops(with(plain, 6, control)) && stops(with(half, 6, control | 0x80)));
    CHECK(stops(with(plain, 6, 0x6000'0020)) && stops(with(key, 9, 0x6000'0000)) && stops(with(key, 9, 0x6000'00A0)) && stops(with(key, 9, 0x6000'0100)));
    CHECK(stops(with(full, 4, 0x6000'0000)) && stops(with(full, 4, 0x6000'0030)));
    // Surface words: the tag, a layout, a reserved bit and formats that are none
    CHECK(stops(with(plain, 0, plain[0] | 0x8000'0000)) && stops(with(plain, 4, plain[4] ^ 0x0100'0000)) && stops(with(plain, 0, plain[0] | 0x00C0'0000)));
    CHECK(stops(with(plain, 0, plain[0] | 0x0020'0000)) && stops(with(plain, 2, plain[2] | 0x0400'0000)) && stops(with(plain, 3, plain[3] | 0x0400'0000)) &&
          stops(with(plain, 7, plain[7] | 0x8000'0000)) && stops(with(full, 0, full[0] ^ 1)) && stops(with(full, 1, kSrc)));
    for (const std::uint32_t format : {11u, 12u, 14u, 16u, 20u, 31u})
        CHECK(stops(copy({format, kSrc, 64}, {format, kDst, 64}, 4, 4)));
    // Alignment of address and stride
    CHECK(stops(copy({U8888, kSrc + 2, 64}, to, 4, 4)) && stops(copy(from, {U8888, kDst, 62}, 4, 4)) && stops(copy({RAW128, kSrc + 8, 64}, {RAW128, kDst, 64}, 4, 4)) &&
          stops(copy({U888, kSrc + 2, 12}, {U888, kDst, 12}, 4, 4)) && stops(copy({U888, kSrc, 16}, {U888, kDst, 12}, 4, 4)));
    // Sizes and places
    CHECK(stops(copy(from, to, 0, 4)) && stops(copy(from, to, 4, 0)) && stops(copy(from, to, 1025, 1)) && stops(copy(from, to, 1, 1025)));
    CHECK(stops(copy({U8, kSrc, 16, 8191, 0}, {U8, kDst, 16}, 1, 1)) && stops(copy({U8, kSrc, 16}, {U8, kDst, 16, 0, 8191}, 1, 1)));
    CHECK(stops(with(plain, 8, pair(32, 31))) && stops(with(half, 8, pair(16, 32))));
    CHECK(stops(halving(from, to, 3, 2)) && stops(halving(from, to, 2, 3)) && stops(halving(from, to, 18, 2)) && stops(halving(from, to, 1026, 2)));
    // Formats that do not go together
    CHECK(stops(copy({RAW32, kSrc, 64}, {U8888, kDst, 64}, 4, 4)) && stops(copy({RAW32, kSrc, 64}, {RAW16, kDst, 64}, 4, 4)) &&
          stops(copy({VYUY, kSrc, 64}, {U565, kDst, 64}, 4, 4)) && stops(filling(0, {RAW32, kDst, 64}, 4, 4)));
    CHECK(stops(halving({VYUY, kSrc, 64}, {VYUY, kDst, 64}, 4, 4)) && stops(halving({RAW16, kSrc, 64}, {RAW16, kDst, 64}, 4, 4)));
    CHECK(stops(keyed({RAW32, kSrc, 64}, {RAW32, kDst, 64}, 4, 4, 0, 0, true)) && stops(keyed({U8888, kSrc, 64}, {U2101010, kDst, 64}, 4, 4, 0, 0, true)) &&
          stops(keyed({U2101010, kSrc, 64}, {U8888, kDst, 64}, 4, 4, 0, 0, true)));
    CHECK(stops(copy({VYUY, kSrc, 64}, {VYUY, kDst, 64}, 3, 1)) && stops(copy({VYUY, kSrc, 64, 1}, {VYUY, kDst, 64}, 2, 1)) &&
          stops(filling(0, {VYUY, kDst, 64, 1}, 2, 1)));
    // Layouts
    const auto tiled = [](std::uint32_t format, std::uint32_t at, unsigned w) { return Side{format, at, static_cast<int>(w * bytes_of(format)), 0, 0, kTiled}; };
    const auto swizzled = [](std::uint32_t format, std::uint32_t at, unsigned w) { return Side{format, at, static_cast<int>(w * bytes_of(format)), 0, 0, kSwizzled}; };
    CHECK(!stops(copy(tiled(U8888, kSrc, 32), tiled(U8888, kDst, 32), 32, 32)));
    CHECK(stops(copy(tiled(U8888, kSrc, 16), {U8888, kDst, 64}, 16, 32)) && stops(copy({U8888, kSrc, 128}, tiled(U8888, kDst, 32), 32, 16)));
    CHECK(stops(copy(tiled(RAW32, kSrc, 32), {RAW32, kDst, 128}, 32, 32)));
    CHECK(stops(copy(swizzled(U8888, kSrc, 12), {U8888, kDst, 48}, 12, 4)) && stops(copy(swizzled(U8888, kSrc, 4), {U8888, kDst, 16}, 4, 3)));
    CHECK(stops(copy(swizzled(VYUY, kSrc, 4), {VYUY, kDst, 8}, 4, 4)));
    CHECK(stops(copy(swizzled(U8888, kSrc, 32), swizzled(U8888, kDst, 32), 32, 32)) && stops(copy(swizzled(U8888, kSrc, 32), tiled(U8888, kDst, 32), 32, 32)) &&
          stops(copy(tiled(U8888, kSrc, 32), swizzled(U8888, kDst, 32), 32, 32)));
    CHECK(stops(copy({U8888, kSrc, 64, 0, 0, kSwizzled}, {U8888, kDst, 16}, 4, 4)) && stops(copy({U8888, kSrc, 16, 4, 0, kSwizzled}, {U8888, kDst, 16}, 4, 4)));
    CHECK(stops(keyed(tiled(U8888, kSrc, 32), {U8888, kDst, 128}, 32, 32, 0, 0, true)));
    CHECK(stops(filling(0, tiled(U8888, kDst, 32), 32, 32)) && stops(halving(tiled(U8888, kSrc, 32), {U8888, kDst, 64}, 32, 32)));
    // Memory that is not there
    CHECK(throws<GpuFault>([&] { p.run(copy({U8, 0x7000'0000, 16}, {U8, kDst, 16}, 4, 4)); }));
    CHECK(throws<GpuFault>([&] { p.run(filling(0, {U8, kGpu + 0x3F'FFF0, 32}, 32, 1)); }));
}

// A transfer context and its ring, as the driver makes them.
struct TransferRing {
    std::uint32_t pointers, ring, context;
    TransferRing(Plane& p) {
        pointers = p.put(Words(2));
        ring = p.put(Words(256));
        context = p.put({0, 0, static_cast<std::uint32_t>(kDirectory), ring, pointers});
    }
    // One command: its size, the words, what it waits for and counts, and its status.
    void add(Plane& p, const Words& words, std::uint32_t wait_value, std::uint32_t wait_at, std::uint32_t done_at, std::uint32_t status_at) {
        Words c(64);
        c[0] = 256;
        c[3] = static_cast<std::uint32_t>(words.size()) + 1;
        *std::copy(words.begin(), words.end(), c.begin() + 4) = kEnd;
        c[30] = 1;  // one source: this count must be reached, and goes up
        c[31] = wait_value;
        c[32] = wait_at;
        c[53] = 0;  // for the next scene's picture
        c[54] = done_at;
        c[55] = 1;
        c[56] = status_at;
        c[57] = 7;
        p.memory().write(ring, c.data(), 256);
    }
};

// A transfer waits for its source and a scene for the transfer; the data are there before
// the counts and the notification say so.
void gpu_transfer_order() {
    Plane p;
    GpuMemory memory = p.memory();
    GpuQueues queues(p.bus);
    const std::uint32_t source_count = p.put(Words(1)), done_count = p.put(Words(1)), notification = p.put(Words(1));
    p.set(kSrc, pattern(64));
    std::vector<std::string> events;
    queues.on_transfer = [&](GpuMemory& context, const Words& words) {
        CHECK(memory.word(notification) == 0 && memory.word(done_count) == 0);
        GpuView view(p.bus, context.directory());
        const std::uint64_t clocks = transfer(view, words);
        events.push_back("transfer");
        return clocks;
    };
    queues.on_geometry = [&](GpuMemory&, const GpuQueues::Geometry&) { return events.push_back("geometry"), 0; };
    queues.on_scene = [&](GpuMemory&, const GpuQueues::Geometry&) {
        CHECK(p.get(kDst, 64) == pattern(64) && memory.word(notification) == 7 && memory.word(done_count) == 1);
        events.push_back("scene");
        return 0;
    };
    const std::uint32_t pointers = p.put(Words(2)), ring = p.put(Words(256)), context = p.put({0, 0, static_cast<std::uint32_t>(kDirectory), ring, pointers});
    const std::uint32_t status = p.put(Words(1)), target = p.put(Words(33)), targets = p.put(Words(4)), lock = p.put({1});
    Words details(66);
    details[65] = lock;
    Words c(256);
    c[0] = 1024;
    c[1] = 1 | 2;
    c[16] = p.put(details);
    c[18] = targets;
    c[19] = target;
    c[22] = 1;
    c[29] = 1;  // the scene reads what the transfer has written once
    c[30] = done_count;
    memory.set_word(target + 4 * 31, status);
    memory.set_word(target + 4 * 32, 0x10);
    memory.write(ring, c.data(), 1024);
    TransferRing transfers(p);
    transfers.add(p, copy({U8888, kSrc, 16}, {U8888, kDst, 16}, 4, 4), 1, source_count, done_count, notification);
    queues.geometry(memory, context);
    queues.transfer(memory, transfers.context);
    queues.run();
    CHECK((events == std::vector<std::string>{"geometry"}) && p.get(kDst, 64) == Data(64, 0) && memory.word(notification) == 0);
    memory.set_word(source_count, 1);  // the source is written
    queues.run();
    CHECK((events == std::vector<std::string>{"geometry", "transfer", "scene"}));
    CHECK(memory.word(source_count) == 2 && memory.word(transfers.pointers + 4) == 256);
}

// Through the whole GPU, by the command that the driver sends.
void gpu_transfer_kick() {
    Plane p;
    Diagnostics diag;
    Scheduler scheduler;
    Sgx gpu(p.bus, diag, scheduler, [&] { return scheduler.now(); });
    GpuMemory memory = p.memory();
    const std::uint32_t host = p.put(Words(16)), ring = p.put(Words(2)), commands = p.put(Words(8 * 256));
    const std::uint32_t control = p.put(Words(64)), program = p.put({0, 0, 0, 0, control});
    memory.set_word(control + 0x04, host);
    memory.set_word(control + 0x08, ring);
    memory.set_word(control + 0xB4, commands);
    gpu.write(0xC84, 4, kDirectory);
    gpu.write(0xA68, 4, program);
    gpu.write(0x8AC0, 4, 1);
    TransferRing transfers(p);
    const std::uint32_t notification = p.put(Words(1));
    const auto kick = [&](const Words& words, std::uint32_t n) {
        transfers.add(p, words, 0, 0, 0, notification);
        memory.set_word(transfers.pointers + 4, 0);
        memory.set_word(commands + 32 * n, 0x0C1);
        memory.set_word(commands + 32 * n + 12, transfers.context);
        memory.set_word(ring, n + 1);
        gpu.write(0x8AC8, 4, 1);
    };
    kick(filling(0x8765'4321, {U8888, kDst, 16}, 4, 4), 0);
    CHECK(memory.word(notification) == 0 && scheduler.until_next_event() != UINT64_MAX);
    scheduler.advance(1'000'000'000);
    CHECK(!diag.stopped() && memory.word(notification) == 7 && p.get(kDst, 64) == bytes_of_words(Words(16, 0x8765'4321), 4));
    memory.set_word(notification, 0);
    Words unknown = filling(0, {U8888, kDst, 16}, 4, 4);
    unknown[4] |= 0x1000;
    kick(unknown, 1);
    CHECK(diag.stopped() && diag.report().kind == "gpu" && memory.word(notification) == 0 && memory.word(ring + 4) == 1);
}

}  // namespace

void register_gpu_transfer_tests(std::map<std::string, std::function<void()>>& tests) {
    tests["gpu_transfer_copy"] = gpu_transfer_copy;
    tests["gpu_transfer_formats"] = gpu_transfer_formats;
    tests["gpu_transfer_yuv"] = gpu_transfer_yuv;
    tests["gpu_transfer_layouts"] = gpu_transfer_layouts;
    tests["gpu_transfer_key"] = gpu_transfer_key;
    tests["gpu_transfer_fill"] = gpu_transfer_fill;
    tests["gpu_transfer_halve"] = gpu_transfer_halve;
    tests["gpu_transfer_unknown"] = gpu_transfer_unknown;
    tests["gpu_transfer_order"] = gpu_transfer_order;
    tests["gpu_transfer_kick"] = gpu_transfer_kick;
}
