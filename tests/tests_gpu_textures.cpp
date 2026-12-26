// The textures of the GPU: every format and every way of laying one out, read from bytes made
// here. docs/hardware/gpu.md.
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <memory>
#include <random>
#include <vector>

#include "hw/gpu/gpu_memory.h"
#include "hw/gpu/lanes.h"
#include "hw/gpu/texture.h"
#include "hw/gpu/usse.h"
#include "test_util.h"

using namespace vitaemu;

namespace {
using Words = std::vector<std::uint32_t>;
using Raw = std::vector<std::uint8_t>;
using Rgba = std::array<float, 4>;

constexpr Addr kDram = 0x4000'0000;
constexpr std::uint32_t kGpu = 0x6000'0000;  // where the GPU sees the memory from kData on
constexpr Addr kData = kDram + 0x10'0000, kDirectory = kDram, kTable = kDram + 0x1000;

// Memory as the GPU sees it, and textures in it.
struct Memory {
    Bus bus;
    std::shared_ptr<Ram> ram = std::make_shared<Ram>(0x50'0000);
    std::uint32_t free = kGpu;
    TextureCache cache;

    Memory() {
        bus.map_ram(kDram, ram, 0, 0x50'0000, "dram");
        bus.write(kDirectory + 4 * (kGpu >> 22), 4, kTable | 1);  // pages of 4 KiB
        for (Addr n = 0; n < 1024; n++)
            bus.write(kTable + 4 * n, 4, (kData + n * 0x1000) | 1);
    }
    std::uint32_t put(const void* data, std::size_t size) {
        free = (free + 15) & ~15u;
        const std::uint32_t at = free;
        GpuMemory(bus, kDirectory).write(at, data, size);
        free += static_cast<std::uint32_t>(size);
        return at;
    }
    std::uint32_t put(const Raw& bytes) { return put(bytes.data(), bytes.size()); }
    const Texture& get(const TextureWords& words) {
        GpuView view(bus, kDirectory);
        return cache.get(view, words);
    }
};

// Bytes from words, the lowest first
Raw bytes_of(const Words& words) {
    Raw out;
    for (const std::uint32_t w : words)
        for (unsigned n = 0; n < 4; n++)
            out.push_back(static_cast<std::uint8_t>(w >> (8 * n)));
    return out;
}

enum : std::uint32_t { kSwizzled = 0, kCube = 2, kLinear = 3, kTiled = 4, kArbitrary = 5, kStrided = 6, kCubeArbitrary = 7 };

// The four words. Types 0 and 2 take powers of 2. normalize: the top bit of the last word.
TextureWords words_of(std::uint32_t type, std::uint32_t format, unsigned width, unsigned height, std::uint32_t at, std::uint32_t swizzle = 0) {
    const bool logs = type == kSwizzled || type == kCube;
    const std::uint32_t size = logs ? static_cast<std::uint32_t>(std::countr_zero(width)) << 16 | static_cast<std::uint32_t>(std::countr_zero(height))
                                    : (width - 1) << 12 | (height - 1);
    const std::uint32_t clamp = type == kCube || type == kCubeArbitrary ? 2u << 6 | 2u << 3 : 0;
    return {(format & 0x80 ? 0x8000'0000u : 0) | clamp, type << 29 | (format & 0x1F) << 24 | size, at, 0x8000'0000u | swizzle << 28};
}

bool near(float a, float b) { return std::fabs(a - b) < 1e-5f; }
bool near(const Rgba& a, const Rgba& b) {
    for (unsigned c = 0; c < 4; c++)
        if (!near(a[c], b[c]))
            return false;
    return true;
}
Rgba pixel(const Texture& t, unsigned x, unsigned y = 0) {
    float out[4][64];
    t.pixel(x, y, 0, out);
    return {out[0][0], out[1][0], out[2][0], out[3][0]};
}
std::uint32_t bits_at(const Texture& t, unsigned channel) { return std::bit_cast<std::uint32_t>(pixel(t, 0)[channel]); }

// The first pixel of a linear 8 x 1 texture whose first bytes are these
const Texture& one(Memory& m, std::uint32_t format, std::uint32_t swizzle, const Words& data, bool normalize = true, std::uint32_t gamma = 0) {
    Words all = data;
    all.resize(16);
    TextureWords words = words_of(kLinear, format, 8, 1, m.put(bytes_of(all)), swizzle);
    if (!normalize)
        words[3] &= 0x7FFF'FFFF;
    words[0] |= gamma << 27;
    return m.get(words);
}

// The first pixel is this; and reading it stops.
bool is(Memory& m, std::uint32_t format, std::uint32_t swizzle, const Words& data, const Rgba& want) {
    return near(pixel(one(m, format, swizzle, data), 0), want);
}
bool stops(Memory& m, const TextureWords& words) {
    return throws<GpuUnknown>([&] { m.get(words); });
}
bool stops(Memory& m, std::uint32_t format, std::uint32_t swizzle, std::uint32_t gamma = 0) {
    return throws<GpuUnknown>([&] { one(m, format, swizzle, {}, true, gamma); });
}

void gpu_texture_numbers() {
    Memory m;
    // Signed: the least number of all is -1 as well
    CHECK(is(m, 0x01, 0, {0x81}, {-1, 0, 0, 0}) && is(m, 0x01, 0, {0x80}, {-1, 0, 0, 0}) && is(m, 0x01, 3, {0x40}, {64 / 127.0f, 64 / 127.0f, 64 / 127.0f, 64 / 127.0f}));
    CHECK(is(m, 0x08, 0, {0x817F}, {1, -1, 0, 0}) && is(m, 0x08, 2, {0x817F}, {1, 1, 1, -1}) && is(m, 0x08, 5, {0x817F}, {-1, 1, 0, 0}));
    CHECK(is(m, 0x0D, 0, {0x7F81'4000}, {0, 64 / 127.0f, -1, 1}) && is(m, 0x0D, 4, {0x0081'4000}, {0, 64 / 127.0f, -1, 1}));
    CHECK(is(m, 0x99, 0, {0x00'817F}, {1, -1, 0, 1}) && is(m, 0x99, 1, {0x00'817F}, {0, -1, 1, 1}));
    CHECK(is(m, 0x09, 0, {0x8000}, {32768 / 65535.0f, 0, 0, 0}) && is(m, 0x09, 5, {0xFFFF}, {1, 1, 1, 1}));
    CHECK(is(m, 0x0A, 0, {0x8000}, {-1, 0, 0, 0}) && is(m, 0x0A, 0, {0x4000}, {16384 / 32767.0f, 0, 0, 0}));
    // 8-3-3-2: alpha, red, green, blue from the top
    CHECK(is(m, 0x03, 0, {0x33E3}, {1, 0, 1, 0x33 / 255.0f}));
    // 5-5-6: two signed and one unsigned, which one by the order
    // (the signed ones get their upper bits once more below, but for the sign)
    CHECK(is(m, 0x06, 0, {15u | 17u << 5 | 63u << 10}, {1, -120 / 127.0f, 1, 1}) && is(m, 0x06, 1, {21u | 18u << 6 | 15u << 11}, {1, -111 / 127.0f, 21 / 63.0f, 1}));
    // 8-8-8 of which two are signed
    CHECK(is(m, 0x14, 0, {0x0081'7FFF}, {1, 1, -1, 1}) && is(m, 0x14, 1, {0x00FF'817F}, {1, -1, 1, 1}));
    // 2-10-10-10, the two bits at the top or at the bottom: as 16-bit floats
    constexpr float kThird = 0x1.554p-2f, kTwoThirds = 0x1.554p-1f;
    CHECK(is(m, 0x0E, 0, {2u << 30 | 1023u << 20 | 341}, {kThird, 0, 1, kTwoThirds}));
    CHECK(is(m, 0x0E, 2, {1023u << 22 | 341u << 12 | 1}, {1, kThird, 0, kThird}));
    CHECK(is(m, 0x0E, 6, {1023u << 22 | 341u << 12 | 1}, {1, kThird, 0, 1}));
    CHECK(is(m, 0x9A, 0, {3u << 30 | 448u << 20 | 512u << 10 | 480}, {1, 2, 0.5f, 1}));
    CHECK(is(m, 0x9A, 1, {3u << 30 | 448u << 20 | 512u << 10 | 480}, {0.5f, 2, 1, 1}));
    CHECK(is(m, 0x0F, 0, {0x0000'FFFF}, {1, 0, 0, 0}) && is(m, 0x10, 0, {0x8001'7FFF}, {1, -1, 0, 0}) && is(m, 0x11, 0, {0xC000'3C00}, {1, -2, 0, 0}));
    CHECK(is(m, 0x12, 0, {0xBFC0'0000}, {-1.5f, 0, 0, 0}) && is(m, 0x13, 0, {0xBFC0'0000}, {1.5f, 0, 0, 0}));
    CHECK(is(m, 0x1E, 0, {0x3F80'0000, 0xC040'0000}, {1, -3, 0, 0}));
    // Three mantissas and one exponent
    CHECK(is(m, 0x19, 0, {24u << 27 | 1u << 18 | 511u << 9 | 5}, {5, 511, 1, 1}) && is(m, 0x19, 1, {24u << 27 | 1u << 18 | 511u << 9 | 5}, {1, 511, 5, 1}));
    // What is not a number keeps its bits
    CHECK(bits_at(one(m, 0x0B, 0, {0xFD5B}), 0) == 0xFFAB'6000);
    // Three small floats, red at the bottom or at the top
    CHECK(is(m, 0x1A, 0, {960u | 1040u << 11 | 448u << 22}, {1, 2.5f, 0.5f, 1}) && is(m, 0x1A, 1, {448u | 1040u << 10 | 960u << 21}, {1, 2.5f, 0.5f, 1}));
    CHECK(pixel(one(m, 0x1A, 0, {1}), 0)[0] == 0x1p-20f && std::isinf(pixel(one(m, 0x1A, 0, {31u << 6}), 0)[0]));
    CHECK(is(m, 0x1C, 0, {0x0000'FFFF, 0xFFFF'8000}, {1, 0, 32768 / 65535.0f, 1}) && is(m, 0x1D, 1, {0x8001'7FFF, 0x7FFF'0000}, {0, -1, 1, 1}));
    CHECK(is(m, 0x1D, 6, {0x8001'7FFF, 0x7FFF'0000}, {1, 0, -1, 1}));
    // Depth above (SD) or below (DS) 8 bits that are not read: its bits behind the point, so never quite 1
    CHECK(pixel(one(m, 0x15, 0, {0xABC0'0000}), 0)[0] == 0.75f && pixel(one(m, 0x15, 1, {0x8000'00AB}), 0)[0] == 0.5f);
    CHECK(pixel(one(m, 0x15, 1, {0xFFFF'FF00}), 0)[0] == 0x1.FFFFFEp-1f && pixel(one(m, 0x15, 0, {0xAB12'3456}, false), 0)[0] == 1193046.0f);
    // 32-bit integers: the bits as they are, and 1 is the largest of them
    CHECK(bits_at(one(m, 0x17, 0, {0xDEAD'BEEF}), 0) == 0xDEAD'BEEF && bits_at(one(m, 0x18, 3, {0x8000'0000}), 3) == 0x8000'0000);
    CHECK(bits_at(one(m, 0x17, 2, {7}), 1) == ~0u && bits_at(one(m, 0x18, 2, {7}), 1) == 0x7FFF'FFFF && bits_at(one(m, 0x1F, 0, {7, 0xFFFF'FFFF}), 1) == 0xFFFF'FFFF);
    // Orders that a format does not have, and formats that there are not
    CHECK(stops(m, 0x08, 6) && stops(m, 0x99, 2) && stops(m, 0x03, 1) && stops(m, 0x15, 2) && stops(m, 0x85, 1));
    CHECK(stops(m, 0x84, 0) && stops(m, 0x16, 0) && stops(m, 0x93, 0));
    // 32-bit values are not mixed, whatever is asked for: the pixel that the place is in
    for (const std::uint32_t format : {0x12u, 0x17u, 0x15u}) {
        Raw bytes(32);
        bytes[4 * 4 + 1] = bytes[4 * 4 + 2] = 64;
        TextureWords words = words_of(kLinear, format, 8, 1, m.put(bytes));
        words[0] |= 0x1600;  // smooth, also between levels
        const Texture& t = m.get(words);
        const float want = pixel(t, 4)[0];
        float u[8], v[8] = {}, out[4][64];
        std::fill_n(u, 8, 0.51f);
        t.sample(u, v, nullptr, out, 8);
        CHECK(want != 0.0f && std::bit_cast<std::uint32_t>(out[0][0]) == std::bit_cast<std::uint32_t>(want) && std::bit_cast<std::uint32_t>(out[0][7]) == std::bit_cast<std::uint32_t>(want));
    }
}

void gpu_texture_as_they_are() {
    Memory m;
    const auto raw = [&](std::uint32_t format, std::uint32_t swizzle, const Words& data) { return pixel(one(m, format, swizzle, data, false), 0); };
    CHECK(near(raw(0x00, 0, {200}), {200, 0, 0, 0}) && near(raw(0x01, 0, {0x81}), {-127, 0, 0, 0}) && near(raw(0x09, 0, {50000}), {50000, 0, 0, 0}));
    // Narrow channels are widened to 8 bits before that, and what a format lacks is its largest number
    CHECK(near(raw(0x05, 0, {31u | 62u << 5 | 1u << 11}), {255, 251, 8, 255}) && near(raw(0x02, 0, {0x4321}), {17, 34, 51, 68}));
    CHECK(near(raw(0x01, 0, {0x80}), {-128, 0, 0, 0}) && near(raw(0x01, 5, {0x80}), {-128, -128, -128, 127}) && near(raw(0x09, 2, {7}), {7, 65535, 65535, 65535}));
    CHECK(near(raw(0x06, 0, {16u | 31u << 5 | 1u << 10}), {-128, -1, 4, 255}) && near(raw(0x14, 0, {0xFF'8003}), {3, -128, -1, 255}) && near(raw(0x99, 0, {0xFF'8003}), {3, -128, -1, 127}));
    CHECK(near(raw(0x0C, 1, {0x0403'0201}), {3, 2, 1, 4}));
    CHECK(near(raw(0x0E, 0, {1023}), {1, 0, 0, 0}));  // this one is 0 to 1 all the same
}

// Between pixels: how far is 64 steps, first across and then down, each rounded. The numbers are
// some of a kit's.
void gpu_texture_mixing() {
    Memory m;
    const auto read = [&](std::uint32_t format, const Words& data, unsigned bytes, unsigned across, unsigned down, bool normalize) {
        // The two lines of 8 pixels start with these, two of them in each
        Raw stored(std::size_t{16} * bytes);
        const Raw all = bytes_of(data);
        std::copy_n(all.begin(), 2 * bytes, stored.begin());
        std::copy_n(all.begin() + 2 * bytes, 2 * bytes, stored.begin() + 8 * bytes);
        TextureWords words = words_of(kLinear, format, 8, 2, m.put(stored));
        words[0] |= 0x1400;
        words[3] &= normalize ? ~0u : 0x7FFF'FFFF;
        const Texture& t = m.get(words);
        float u[8], v[8], out[4][64];
        // Just before the next step: what is left over is cut off
        std::fill_n(u, 8, (0.5f + (static_cast<float>(across) + 0.97f) / 64) / 8);
        std::fill_n(v, 8, (0.5f + (static_cast<float>(down) + 0.97f) / 64) / 2);
        t.sample(u, v, nullptr, out, 8);
        CHECK(std::bit_cast<std::uint32_t>(out[0][0]) == std::bit_cast<std::uint32_t>(out[0][7]));
        t.sample(u, v, nullptr, out, 1);
        CHECK(std::bit_cast<std::uint32_t>(out[0][0]) == std::bit_cast<std::uint32_t>(out[0][7]));
        return out[0][0];
    };
    const auto rgba8 = [](unsigned red) { return red | 0x0102'0300u; };
    const Words bytes{rgba8(227), rgba8(68), rgba8(187), rgba8(49)};
    CHECK(read(0x0C, bytes, 4, 3, 9, false) == 215.0f && read(0x0C, bytes, 4, 3, 9, true) == 215.0f / 255.0f);
    const Words shorts{64865 | 28440u << 16, 33814 | 57168u << 16};
    CHECK(read(0x09, shorts, 2, 50, 41, false) == 46434.0f && read(0x09, shorts, 2, 50, 41, true) == 46434.0f / 65535.0f);
    // 16-bit floats: the smaller of two loses the bits below the larger one's last; a half goes away from 0
    CHECK(read(0x0B, {0xC3CE'BDC4, 0x457C'47DE}, 2, 25, 46, true) == 0x1.14p+2f);
    CHECK(read(0x0B, {0xC3CE'BDC4, 0x457C'47DE}, 2, 25, 0, true) == -0x1.338p+1f);
    CHECK(std::bit_cast<std::uint32_t>(read(0x0B, {0x7C00'FC00, 0x3C00'3C00}, 2, 25, 0, true)) == 0x7FFF'E000);
    for (const std::uint32_t none : {0x7E00'3C00u, 0x3C00'FE00u})  // on either side
        CHECK(std::bit_cast<std::uint32_t>(read(0x0B, {none, none}, 2, 25, 0, true)) == 0x7FFF'E000);
    // One byte is that byte over 255, to the last bit
    for (unsigned n = 0; n < 256; n++)
        CHECK(read(0x0C, {n, n, n, n}, 4, 17, 5, true) == static_cast<float>(n) / 255.0f);
}

// Between two levels, 16-bit floats go by a rule of their own; the numbers are a dev kit's.
void gpu_texture_levels_of_floats() {
    Memory m;
    const auto between = [&](unsigned one, unsigned other, unsigned steps) {
        Raw stored;
        for (unsigned n = 0; n < 64 + 16; n++) {
            const unsigned v = n < 64 ? one : other;
            stored.insert(stored.end(), {static_cast<std::uint8_t>(v), static_cast<std::uint8_t>(v >> 8)});
        }
        TextureWords words = words_of(kSwizzled, 0x0B, 8, 8, m.put(stored));
        words[0] |= 1u << 17 | 1u << 9;
        const float place = 0.3f, level = static_cast<float>(steps) / 64.0f;
        float out[4][64];
        m.get(words).sample(&place, &place, &level, out, 1);
        return static_cast<unsigned>(to_half(out[0][0]));
    };
    // The smaller one keeps four bits below the larger one's last; a half goes away from 0
    CHECK(between(0xCB55, 0x2EB8, 27) == 0xC837 && between(0xC3A1, 0x088E, 55) == 0xB84A && between(0xAE53, 0x1469, 61) == 0x9B63);
    CHECK(between(0x13E6, 0x0AE5, 61) == 0x0C07 && between(0x33B2, 0x1460, 61) == 0x224B && between(0x45F9, 0x2FBC, 11) == 0x44F8);
    // What is below the least number with all its bits counts as 0, before and after
    CHECK(between(0x0097, 0x0F23, 1) == 0 && between(0x0097, 0x0F23, 31) == 0x0AEA && between(0x1874, 0x02A9, 63) == 0);
    // And within the levels too: pixels of 2A9 and 17FA, one step of 64 from the first, are 0 as soon as there is a second level
    Raw stored;
    for (unsigned n = 0; n < 64 + 16; n++) {
        const unsigned v = n < 64 ? 0x02A9 : n & 2 ? 0x17FA : 0x02A9;  // the second level's columns
        stored.insert(stored.end(), {static_cast<std::uint8_t>(v), static_cast<std::uint8_t>(v >> 8)});
    }
    TextureWords words = words_of(kSwizzled, 0x0B, 8, 8, m.put(stored));
    words[0] |= 1u << 17 | 1u << 9 | 0x1400;
    const float across = (0.5f + 1.5f / 64) / 4, down = 0.3f, level = 0.5f, none = 0.0f;
    float out[4][64];
    m.get(words).sample(&across, &down, &level, out, 1);
    CHECK(out[0][0] == 0.0f);
    m.get(words).sample(&across, &down, &none, out, 1);
    CHECK(to_half(out[0][0]) == 0x02A9);
}

// What a query gives: which of the four values, and how many registers. As a dev kit has it.
void gpu_texture_queries() {
    using As = Texture::As;
    Memory m;
    const auto asked = [&](std::uint32_t format, std::uint32_t swizzle, const Words& data, As as, bool partial) {
        const Texture& t = one(m, format, swizzle, data);
        float texel[4][64];
        std::uint32_t out[4][64];
        t.pixel(0, 0, 0, texel);
        const unsigned count = t.registers(as, t.share(as, partial), texel, out, 1);
        Words given;
        for (unsigned n = 0; n < count; n++)
            given.push_back(out[n][0]);
        return given;
    };
    const auto both = [&](std::uint32_t format, std::uint32_t swizzle, const Words& data, As as, const Words& whole, const Words& partial) {
        return asked(format, swizzle, data, as, false) == whole && asked(format, swizzle, data, as, true) == partial;
    };
    constexpr std::uint32_t kOne = 0x3F80'0000, X = 0x4049'0FDB, Y = 0xC000'0000;
    // One or two channels in the first order are all there is; in any other all four are given. A
    // query for fewer gets the channels that are stored, in the order in which they come up.
    for (const As as : {As::Stored, As::Float}) {
        CHECK(both(0x12, 0, {X}, as, {X}, {X}) && both(0x12, 1, {X}, as, {X, 0, 0, 0}, {X}));
        CHECK(both(0x12, 2, {X}, as, {X, kOne, kOne, kOne}, {X}) && both(0x12, 6, {X}, as, {0, 0, 0, X}, {X}) && both(0x12, 7, {X}, as, {kOne, kOne, kOne, X}, {X}));
        CHECK(both(0x1E, 0, {X, Y}, as, {X, Y}, {X, Y}) && both(0x1E, 1, {X, Y}, as, {X, Y, 0, 0}, {X, Y}) && both(0x1E, 2, {X, Y}, as, {X, X, X, Y}, {X, Y}));
        CHECK(both(0x1E, 3, {X, Y}, as, {Y, Y, Y, X}, {Y, X}) && both(0x1E, 4, {X, Y}, as, {X, Y, X, Y}, {X, Y}) && both(0x1E, 5, {X, Y}, as, {Y, X, 0, 0}, {Y, X}));
    }
    // By halves of registers one channel comes with the last of the four.
    CHECK(both(0x00, 0, {0xFF}, As::Half, {0x3C00}, {0x3C00}) && both(0x00, 1, {0xFF}, As::Half, {0x3C00, 0}, {0x3C00}));
    CHECK(both(0x00, 5, {0}, As::Half, {0, 0x3C00'0000}, {0x3C00'0000}) && both(0x00, 6, {0xFF}, As::Half, {0, 0x3C00'0000}, {0x3C00'0000}));
    CHECK(both(0x07, 0, {0x00FF}, As::Half, {0x3C00}, {0x3C00}) && both(0x07, 3, {0x00FF}, As::Half, {0, 0x3C00'0000}, {0x3C00'0000}));
    // As stored, a 1 of the order is the largest number, and floats keep their bits.
    CHECK(both(0x0A, 0, {0x4000}, As::Stored, {0x4000}, {0x4000}) && both(0x0A, 2, {0x4000}, As::Stored, {0x7FFF'4000, 0x7FFF'7FFF}, {0x7FFF'4000}));
    CHECK(both(0x0A, 6, {0x4000}, As::Stored, {0, 0x4000'0000}, {0x4000'0000}));
    CHECK(both(0x0F, 0, {0x8000'1234}, As::Stored, {0x8000'1234}, {0x8000'1234}) && both(0x0F, 3, {0x8000'1234}, As::Stored, {0x8000'8000, 0x1234'8000}, {0x1234'8000}));
    CHECK(both(0x0B, 0, {0xFD5B}, As::Stored, {0xFD5B}, {0xFD5B}) && both(0x0B, 0, {0xFD5B}, As::Half, {0xFD5B}, {0xFD5B}) && both(0x0B, 2, {0xFD5B}, As::Stored, {0x3C00'FD5B, 0x3C00'3C00}, {0x3C00'FD5B}));
    CHECK(both(0x17, 2, {7}, As::Stored, {7, ~0u, ~0u, ~0u}, {7}) && both(0x18, 5, {7}, As::Stored, {7, 7, 7, 0x7FFF'FFFF}, {7}));
    // Three channels or four, and bytes, are the same for both.
    CHECK(both(0x00, 2, {0x80}, As::Stored, {0xFFFF'FF80}, {0xFFFF'FF80}) && both(0x07, 0, {0x8040}, As::Stored, {0x8040}, {0x8040}));
    CHECK(both(0x98, 0, {0x11'2233}, As::Stored, {0xFF11'2233}, {0xFF11'2233}) && both(0x98, 0, {0xFF'FFFF}, As::Float, {kOne, kOne, kOne, kOne}, {kOne, kOne, kOne, kOne}));
    CHECK(both(0x0C, 0, {0xFF00'00FF}, As::Half, {0x3C00, 0x3C00'0000}, {0x3C00, 0x3C00'0000}));
    // The depth, wherever it is, is one number of 24 bits.
    CHECK(both(0x15, 0, {0xAB80'0000}, As::Float, {0x3F00'0000}, {0x3F00'0000}) && both(0x15, 1, {0x8000'00AB}, As::Float, {0x3F00'0000}, {0x3F00'0000}));
    CHECK(both(0x15, 0, {0xAB12'3456}, As::Stored, {0x12'3456}, {0x12'3456}) && both(0x15, 1, {0xAB12'3456}, As::Stored, {0xAB'1234}, {0xAB'1234}));
}

float as_half(float v) { return from_half(to_half(v)); }
float linear_of(float v) { return std::pow((v + 0.055f) / 1.055f, 2.4f); }

void gpu_texture_gamma() {
    Memory m;
    // All four channels are 16-bit floats then
    const float half = as_half(linear_of(128 / 255.0f)), rest = as_half(128 / 255.0f);
    CHECK(std::fabs(half - 0.21586f) < 1e-4f && rest == 0x1.01p-1f);
    const auto turned = [&](std::uint32_t format, std::uint32_t swizzle, const Words& data, std::uint32_t gamma, bool normalize = true) {
        return pixel(one(m, format, swizzle, data, normalize, gamma), 0);
    };
    // Red, green and blue; alpha stays, wherever the order puts it. Always 0 to 1.
    CHECK(near(turned(0x0C, 0, {0x8000'FF80}, 1), {half, 1, 0, rest}) && near(turned(0x0C, 2, {0x80FF'0080}, 1), {half, 1, 0, rest}));
    CHECK(near(turned(0x0C, 0, {0x8000'FF80}, 1, false), {half, 1, 0, rest}));
    // One or two channels, by the mode; the swizzle comes afterwards
    CHECK(near(turned(0x07, 0, {0x8080}, 1), {half, rest, 0, 0}) && near(turned(0x07, 0, {0x8080}, 3), {half, half, 0, 0}));
    CHECK(near(turned(0x00, 6, {0x80}, 1), {0, 0, 0, half}));
    Raw palette(1024);
    palette[4] = palette[5] = palette[6] = palette[7] = 128;
    m.free = (m.free + 63) & ~63u;  // a palette starts on 64 bytes
    const std::uint32_t at = m.put(palette);
    TextureWords words = words_of(kLinear, 0x95, 8, 1, m.put(Raw(8, 1)));
    words[3] |= at >> 6;
    words[0] |= 1u << 27;
    CHECK(near(pixel(m.get(words), 0), {half, half, half, rest}));
    CHECK(stops(m, 0x00, 0, 2) && stops(m, 0x01, 0, 1) && stops(m, 0x0C, 0, 3) && stops(m, 0x89, 0, 1));
}

std::uint32_t rgba(unsigned r, unsigned g, unsigned b, unsigned a = 255) { return r | g << 8 | b << 16 | a << 24; }

// A picture of blocks: swizzled, its sides powers of 2
const Texture& blocks_of(Memory& m, std::uint32_t format, unsigned width, unsigned height, const Words& blocks, std::uint32_t swizzle = 0) {
    Words all = blocks;
    all.resize(64);
    return m.get(words_of(kSwizzled, format, width, height, m.put(bytes_of(all)), swizzle));
}

void gpu_texture_blocks() {
    Memory m;
    // Picks 0 to 7 for the first eight pixels, three bits each
    constexpr std::uint32_t kEight = 0xFAC688;
    const auto two_ends = [](std::uint32_t a, std::uint32_t b) { return Words{a | b << 8 | kEight << 16, kEight >> 16}; };
    const Texture& t = blocks_of(m, 0x88, 4, 4, two_ends(255, 0));
    static constexpr int kSix[8] = {255, 0, 219, 182, 146, 109, 73, 36};  // sevenths, rounded
    for (unsigned n = 0; n < 8; n++)
        CHECK(near(pixel(t, n % 4, n / 4), {kSix[n] / 255.0f, 0, 0, 0}));
    // The first end not the larger one: four between, then the least and the most. -128 is -127.
    const Texture& s = blocks_of(m, 0x89, 4, 4, two_ends(0x80, 127));
    static constexpr int kFour[8] = {-127, 127, -76, -25, 25, 76, -127, 127};
    for (unsigned n = 0; n < 8; n++)
        CHECK(near(pixel(s, n % 4, n / 4), {kFour[n] / 127.0f, 0, 0, 0}));
    // Two channels, 8 bytes each
    Words both = two_ends(255, 0);
    both.insert(both.end(), {0x8181, 0});
    CHECK(near(pixel(blocks_of(m, 0x8A, 4, 4, both), 1), {0, 0x81 / 255.0f, 0, 0}));
    CHECK(near(pixel(blocks_of(m, 0x8B, 4, 4, {0x817F, 0, 0x4040, 0}), 3, 3), {1, 64 / 127.0f, 0, 0}));
    CHECK(near(pixel(blocks_of(m, 0x8B, 4, 4, {0x817F, 0, 0x4040, 0}, 2), 0), {1, 1, 1, 64 / 127.0f}));
    // UBC1 with alpha left out: the fourth colour of a three colour block is black, and solid
    const Words clear{0xF800'001F, 0x0000'00FF};
    CHECK(blocks_of(m, 0x85, 4, 4, clear).pixel(0, 0) == 0);
    CHECK(blocks_of(m, 0x85, 4, 4, clear, 4).pixel(0, 0) == rgba(0, 0, 0));
    // What lies between two colours is rounded: thirds and, in a three colour block, halves
    const Texture& c = blocks_of(m, 0x85, 4, 4, {(5u | 5u << 5 | 5u << 11) << 16 | (6u | 6u << 5 | 7u << 11), 0xE4});  // 57 24 49, 41 20 41
    CHECK(c.pixel(0, 0) == rgba(57, 24, 49) && c.pixel(1, 0) == rgba(41, 20, 41) && c.pixel(2, 0) == rgba(52, 23, 46) && c.pixel(3, 0) == rgba(46, 21, 44));
    const Texture& three = blocks_of(m, 0x85, 4, 4, {(1u | 8u << 11) << 16, 0xE4});  // 0 and 66, 0, 8
    CHECK(three.pixel(2, 0) == rgba(33, 0, 4) && three.pixel(3, 0) == 0);
    const Texture& odd = blocks_of(m, 0x85, 4, 4, {4u << 16, 0xE4});  // 0 and 33
    CHECK(odd.pixel(2, 0) == rgba(0, 0, 17));
    // Three colour blocks are there in UBC2 and UBC3 as well: the fourth is black, the alpha its own
    CHECK(blocks_of(m, 0x86, 4, 4, {0x9999'9999, 0x9999'9999, 4u << 16, 0xE4}).pixel(3, 0) == rgba(0, 0, 0, 153));
    CHECK(blocks_of(m, 0x87, 4, 4, {0x0000'8080, 0, 4u << 16, 0xE4}).pixel(2, 0) == rgba(0, 0, 17, 128));
}

// A PVRT block with two solid colours: red, green and blue of 5, 5 and 4 bits, and of 5, 5 and 5.
std::uint32_t colours_of(unsigned r0, unsigned g0, unsigned b0, unsigned r1, unsigned g1, unsigned b1, bool m = false, bool h_bit = true) {
    const std::uint32_t first = (h_bit ? 0x8000u : 0) | r0 << 10 | g0 << 5 | b0 << 1 | (m ? 1 : 0);
    return (0x8000u | r1 << 10 | g1 << 5 | b1) << 16 | first;
}

// Four blocks of 4 x 4 or 8 x 4, line by line, stored swizzled (the second lies below the first)
const Texture& pvrt(Memory& m, std::uint32_t format, const std::array<std::array<std::uint32_t, 2>, 4>& blocks) {
    const unsigned width = format == 0x80 || format == 0x82 ? 16 : 8;
    Words stored;
    for (const unsigned n : {0u, 2u, 1u, 3u})
        stored.insert(stored.end(), blocks[n].begin(), blocks[n].end());
    return blocks_of(m, format, width, 8, stored);
}

void gpu_texture_pvrt() {
    Memory m;
    // The same colours everywhere, red and green: picks 0 to 3 are 0, 3, 5 and 8 eighths of the way
    const std::uint32_t red_green = colours_of(31, 0, 0, 0, 31, 0);
    const std::array<std::uint32_t, 2> one_block{0xE4, red_green};
    const Texture& t = pvrt(m, 0x81, {one_block, one_block, one_block, one_block});
    CHECK(t.pixel(0, 0) == rgba(255, 0, 0) && t.pixel(1, 0) == rgba(159, 95, 0) && t.pixel(2, 0) == rgba(95, 159, 0) && t.pixel(3, 0) == rgba(0, 255, 0));
    CHECK(t.pixel(4, 4) == rgba(255, 0, 0) && t.pixel(5, 4) == t.pixel(1, 0));
    // The colours change from one block's middle to the next, around the edges too: black to white
    const std::array<std::uint32_t, 2> black{0, colours_of(0, 0, 0, 0, 0, 0)}, white{0, colours_of(31, 31, 15, 31, 31, 31)};
    const Texture& g = pvrt(m, 0x81, {black, white, black, white});
    CHECK(g.pixel(2, 2) == rgba(0, 0, 0) && g.pixel(6, 2) == rgba(255, 255, 255) && g.pixel(4, 2) == rgba(127, 127, 127));
    CHECK(g.pixel(0, 2) == rgba(127, 127, 127) && g.pixel(3, 2) == rgba(63, 63, 63) && g.pixel(2, 4) == g.pixel(2, 2));
    // The other kind of block: pick 2 is halfway, without alpha
    const std::array<std::uint32_t, 2> punched{0xE4, colours_of(31, 0, 0, 0, 31, 0, true)};
    const Texture& p = pvrt(m, 0x81, {punched, punched, punched, punched});
    CHECK(p.pixel(1, 0) == rgba(127, 127, 0) && p.pixel(2, 0) == rgba(127, 127, 0, 0) && p.pixel(3, 0) == rgba(0, 255, 0));
    // Colours with alpha: 3 bits of it, 4 of red, green and blue (3 for the first one's blue)
    const std::array<std::uint32_t, 2> thin{0xC0, (7u << 12 | 15u << 8 | 3u << 4 | 9u) << 16 | 7u << 12 | 2u << 8 | 7u << 1};
    const Texture& a = pvrt(m, 0x81, {thin, thin, thin, thin});
    // They are made 5 bits (4 of alpha), mixed as those, and made 8 bits after that
    CHECK(a.pixel(0, 0) == rgba(33, 0, 255, 238) && a.pixel(3, 0) == rgba(255, 49, 156, 238));

    // 2 bits a pixel, a bit each
    const std::array<std::uint32_t, 2> bit{0xA, red_green};
    const Texture& b = pvrt(m, 0x80, {bit, bit, bit, bit});
    CHECK(b.pixel(0, 0) == rgba(255, 0, 0) && b.pixel(1, 0) == rgba(0, 255, 0) && b.pixel(3, 0) == rgba(0, 255, 0) && b.pixel(8, 4) == b.pixel(0, 0));
    // or two bits for every other pixel, and between them the mean of the eighths around: of all
    // four, of those beside or of those above and below. Here the first pick is 0, all else 3.
    const auto between = [&](std::uint32_t picks) {
        const std::array<std::uint32_t, 2> block{picks, colours_of(31, 0, 0, 0, 31, 0, true)};
        return pvrt(m, 0x80, {block, block, block, block}).pixel(1, 0);
    };
    CHECK(between(0xFFFF'FFFC) == rgba(63, 191, 0));   // all four: (0 + 8 + 8 + 8 + 2) / 4
    CHECK(between(0xFFEF'FFFD) == rgba(127, 127, 0));  // beside: (0 + 8 + 1) / 2
    CHECK(between(0xFFFF'FFFD) == rgba(0, 255, 0));    // above and below
}

void gpu_texture_pvrt_second() {
    Memory m;
    const std::array<std::uint32_t, 2> black{0, colours_of(0, 0, 0, 0, 0, 0, false, false)}, white{0, colours_of(31, 31, 15, 31, 31, 31, false, false)};
    const Texture& g = pvrt(m, 0x83, {black, white, black, white});
    CHECK(g.pixel(4, 2) == rgba(127, 127, 127));
    // The upper left block of the four says that the colours are not mixed: each pixel then has
    // its own block's
    const std::array<std::uint32_t, 2> still{0, colours_of(0, 0, 0, 0, 0, 0, false, true)};
    const Texture& h = pvrt(m, 0x83, {still, white, still, white});
    CHECK(h.pixel(4, 2) == rgba(255, 255, 255) && h.pixel(3, 2) == rgba(0, 0, 0) && h.pixel(0, 2) == rgba(127, 127, 127));
    // Not mixed and the other kind: the picks choose from a palette of the four blocks around.
    // Blocks red, green; blue, white, each in its first colour; black as the second of the first.
    const std::array<std::uint32_t, 2> red{0, colours_of(31, 0, 0, 0, 0, 0, true, true)}, green{0, colours_of(0, 31, 0, 0, 0, 0, true, false)},
        blue{0, colours_of(0, 0, 15, 0, 0, 0, false, false)}, light{0, colours_of(31, 31, 15, 0, 0, 0, false, false)};
    // pick 0 at (5, 3): three along and one down from the middle of the red block
    const Texture& k = pvrt(m, 0x83, {red, green, blue, light});
    CHECK(k.pixel(5, 3) == rgba(255, 255, 255) && k.pixel(2, 2) == rgba(255, 0, 0));
    const std::array<std::uint32_t, 2> red_picks{1u << 20, red[1]};  // pick 1 at (2, 2)
    CHECK(pvrt(m, 0x83, {red_picks, green, blue, light}).pixel(2, 2) == rgba(159, 0, 0));
    // The other kind without that: pick 2 is transparent black
    const std::array<std::uint32_t, 2> punched{0xE4, colours_of(31, 0, 0, 0, 31, 0, true, false)};
    const Texture& p = pvrt(m, 0x83, {punched, punched, punched, punched});
    CHECK(p.pixel(2, 0) == 0 && p.pixel(1, 0) == rgba(127, 127, 0));
    // With alpha, the second colour reaches all of it
    const std::array<std::uint32_t, 2> thin{0xC0, (7u << 12) << 16 | 7u << 12};
    const Texture& a = pvrt(m, 0x83, {thin, thin, thin, thin});
    CHECK(a.pixel(0, 0) == rgba(0, 0, 0, 238) && a.pixel(3, 0) == rgba(0, 0, 0, 255));
    // and 2 bits a pixel reads the same way
    const std::array<std::uint32_t, 2> bit{0xA, colours_of(31, 0, 0, 0, 31, 0, false, false)};
    CHECK(pvrt(m, 0x82, {bit, bit, bit, bit}).pixel(1, 0) == rgba(0, 255, 0));
}

// A line of any length and of any numbers, sixteen pixels at a time and one by one
void gpu_yuv_lines() {
    std::mt19937 random(7);
    for (unsigned round = 0; round < 2000; round++) {
        FromYuv k;
        for (unsigned c = 0; c < 3; c++) {
            for (std::int32_t& by : k.by[c])
                by = round % 8 == 0 ? (random() % 2 ? 2047 : -2048) : static_cast<std::int32_t>(random() % 4096) - 2048;
            k.add[c] = (static_cast<std::int32_t>(random() % 8192) - 4096) * 256;
        }
        const unsigned count = 1 + random() % 70, apart = 1 + round % 2, order = round / 2 % 2;
        // Each as long as it has to be, so that a look past the end is seen by the host's own checks
        std::vector<std::uint8_t> luma(count), colours[2];
        for (std::uint8_t& v : luma)
            v = static_cast<std::uint8_t>(round % 8 == 0 ? random() % 2 * 255 : random());
        for (std::vector<std::uint8_t>& v : colours) {
            v.resize(std::size_t{(count + 1) / 2} * apart);
            for (std::uint8_t& one : v)
                one = static_cast<std::uint8_t>(round % 8 == 0 ? random() % 2 * 255 : random());
        }
        const std::uint8_t* const cb = apart == 2 ? colours[0].data() + order : colours[0].data();
        const std::uint8_t* const cr = apart == 2 ? colours[0].data() + 1 - order : colours[1].data();
        for (const bool at_once : {false, true}) {
            std::vector<std::uint32_t> out(count + 1, 0x1234'5678);
            allow_eights(at_once);
            from_yuv_line(k, luma.data(), cb, cr, apart, out.data(), count);
            for (unsigned x = 0; x < count; x++)
                for (unsigned c = 0; c < 3; c++) {
                    const double sum = (1.0 * k.by[c][0] * luma[x] + 1.0 * k.by[c][1] * cb[x / 2 * apart] + 1.0 * k.by[c][2] * cr[x / 2 * apart] + k.add[c]) / 512;
                    CHECK((out[x] >> 8 * c & 255) == static_cast<std::uint32_t>(std::clamp(std::floor(sum + 0.5), 0.0, 255.0)) && out[x] >> 24 == 255);
                }
            CHECK(out[count] == 0x1234'5678);
        }
    }
    allow_eights(true);
}

void gpu_texture_yuv() {
    Memory m;
    // Red is Y, green Cb, blue Cr; the second matrix the other way about
    m.cache.conversions[0] = {512, 0, 512, 0, 512, 0};
    m.cache.conversions[1] = {0, 512u << 16, 0, 0, 0, 0};  // red is Cb, the others nothing
    // Two pixels in four bytes: Cr, Y, Cb, Y and three more orders
    const std::array<Raw, 4> orders{Raw{30, 10, 20, 11}, Raw{20, 10, 30, 11}, Raw{10, 30, 11, 20}, Raw{10, 20, 11, 30}};
    for (std::uint32_t n = 0; n < 4; n++)
        for (const std::uint32_t type : {kLinear, kStrided}) {
            Raw bytes(64);
            std::copy(orders[n].begin(), orders[n].end(), bytes.begin());
            TextureWords words = words_of(type, 0x92, 2, 2, m.put(bytes), n);
            if (type == kStrided)
                words[0] = 0x8000'0000 | 1u << 17;  // lines of 36 bytes
            const Texture& t = m.get(words);
            CHECK(t.pixel(0, 0) == rgba(10, 20, 30) && t.pixel(1, 0) == rgba(11, 20, 30));
        }
    Raw bytes{30, 10, 20, 11};
    bytes.resize(64);
    CHECK(m.get(words_of(kLinear, 0x92, 2, 1, m.put(bytes), 4)).pixel(0, 0) == rgba(20, 0, 0));
    // Y for every pixel, then Cr and Cb (or Cb and Cr) in turns for every four
    Raw planes(128);
    planes[0] = 10, planes[1] = 11, planes[8] = 12;  // lines of 8
    planes[16] = 30, planes[17] = 20;                // a count of copies: as if 8 x 2
    const std::uint32_t at = m.put(planes);
    const Texture& t = m.get(words_of(kLinear, 0x90, 2, 2, at));
    CHECK(t.pixel(0, 0) == rgba(10, 20, 30) && t.pixel(1, 0) == rgba(11, 20, 30) && t.pixel(0, 1) == rgba(12, 20, 30));
    CHECK(m.get(words_of(kLinear, 0x90, 2, 2, at, 1)).pixel(0, 0) == rgba(10, 30, 20));
    // 24 x 4 is spaced as 32 x 4 with a count of copies, and as it is with a count of none
    Raw wide(512);
    wide[0] = 10;
    wide[24 * 4] = 1, wide[24 * 4 + 1] = 2;
    wide[32 * 4] = 3, wide[32 * 4 + 1] = 4;
    const std::uint32_t from = m.put(wide);
    TextureWords words = words_of(kLinear, 0x90, 24, 4, from);
    CHECK(m.get(words).pixel(0, 0) == rgba(10, 4, 3));
    words[0] |= 15u << 17;
    CHECK(m.get(words).pixel(0, 0) == rgba(10, 2, 1));
    // As they are: 0 to 255
    words[3] &= 0x7FFF'FFFF;
    CHECK(near(pixel(m.get(words), 0), {10, 2, 1, 255}));
    // Each smaller copy is a picture with planes of its own, behind the one before: 60 x 36 in
    // lines of 64, for 64 x 64, behind 120 x 72, for 128 x 128
    Raw copies(128 * 128 * 3 / 2 + 64 * 64 * 3 / 2);
    copies[0] = 1, copies[128 * 128] = 2, copies[128 * 128 + 1] = 3, copies[128 * 128 + 64 * 64] = 4;
    Raw::value_type* const second = &copies[128 * 128 * 3 / 2];
    second[0] = 10, second[64 + 2] = 11;                        // Y: the first line and the next one
    second[64 * 64] = 20, second[64 * 64 + 1] = 21;             // two planes in one: the first pair
    second[64 * 64 + 2 + 64] = 22, second[64 * 64 + 3 + 64] = 23;  // and one of the next line
    second[64 * 64 + 32 * 32] = 24;                             // a third plane
    const std::uint32_t behind = m.put(copies);
    const auto with_copies = [&](std::uint32_t format, unsigned width, unsigned height, std::uint32_t count) {
        TextureWords made = words_of(kLinear, format, width, height, behind);
        made[0] |= count << 17;
        return made;
    };
    const Texture& two = m.get(with_copies(0x90, 120, 72, 1));
    CHECK(two.pixel(0, 0) == rgba(1, 3, 2) && two.smaller.size() == 1 && two.smaller[0].width == 60 && two.smaller[0].height == 36);
    CHECK(two.smaller[0].pixel(0, 0) == rgba(10, 21, 20) && two.smaller[0].pixel(2, 1) == rgba(11, 0, 0) && two.smaller[0].pixel(2, 2) == rgba(0, 23, 22));
    const Texture& three = m.get(with_copies(0x91, 120, 72, 1));
    CHECK(three.pixel(0, 0) == rgba(1, 2, 4) && three.smaller[0].pixel(0, 0) == rgba(10, 20, 24) && three.smaller[0].width == 60);
    CHECK(stops(m, with_copies(0x91, 120, 72, 15)));  // which the library does not make
    CHECK(!stops(m, with_copies(0x90, 16, 32, 0)) && stops(m, with_copies(0x90, 16, 32, 1)));  // narrower than any that was looked at
    CHECK(stops(m, words_of(kSwizzled, 0x92, 4, 4, at)) && stops(m, words_of(kLinear, 0x92, 3, 2, at)) && stops(m, words_of(kTiled, 0x90, 32, 32, at)));
}

// A texture of 8888 whose pixels count up from `from`, in the order in which they are stored
std::uint32_t counting(Memory& m, std::size_t pixels, std::uint32_t from = 0) {
    Words words(pixels);
    for (std::size_t n = 0; n < pixels; n++)
        words[n] = from + static_cast<std::uint32_t>(n);
    return m.put(bytes_of(words));
}

void gpu_texture_copies() {
    Memory m;
    // Linear, 20 x 8 with two copies: lines of 24, and the next one as far off as for 32 x 8
    TextureWords words = words_of(kLinear, 0x0C, 20, 8, counting(m, 512));
    words[0] |= 2u << 17;
    const Texture& t = m.get(words);
    CHECK(t.pixel(1, 1) == 25 && t.smaller.size() == 2);
    CHECK(t.smaller[0].width == 10 && t.smaller[0].height == 4 && t.smaller[0].pixel(1, 1) == 256 + 17);
    CHECK(t.smaller[1].width == 5 && t.smaller[1].pixel(1, 1) == 256 + 64 + 9);
    // Tiled: whole tiles, spaced as for the powers of 2
    words = words_of(kTiled, 0x0C, 65, 66, counting(m, 128 * 128 + 4096));
    words[0] |= 1u << 17;
    const Texture& tiled = m.get(words);
    CHECK(tiled.pixel(33, 1) == 1024 + 32 + 1 && tiled.smaller[0].width == 32 && tiled.smaller[0].pixel(1, 1) == 128 * 128 + 33);
    // Swizzled, of any size: placed as in 8 x 4
    words = words_of(kArbitrary, 0x0C, 6, 3, counting(m, 64));
    words[0] |= 1u << 17;
    const Texture& any = m.get(words);
    CHECK(any.width == 6 && any.height == 3 && any.pixel(5, 2) == 22 && any.smaller[0].width == 3 && any.smaller[0].pixel(2, 0) == 32 + 4);
    // A least level: nothing is read above it
    words = words_of(kLinear, 0x0C, 16, 16, counting(m, 512));
    words[0] |= 2u << 17;
    words[3] |= 1u << 26;
    const Texture& least = m.get(words);
    const float u = 0.0f, v = 0.0f;
    float out[4][64];
    least.sample(&u, &v, nullptr, out, 1);
    CHECK(near(out[1][0], 1 / 255.0f) && out[0][0] == 0.0f);  // pixel 256
    float us[8] = {}, vs[8] = {};
    least.sample(us, vs, nullptr, out, 8);
    CHECK(near(out[1][7], 1 / 255.0f));
    words[2] |= 1;  // its high bits: level 5 of three
    const Texture& last = m.get(words);
    last.sample(&u, &v, nullptr, out, 1);
    CHECK(near(out[0][0], 64 / 255.0f) && near(out[1][0], 1 / 255.0f));  // pixel 320
}

void gpu_texture_cubes() {
    Memory m;
    // Six faces of 4 x 4, one behind the other; face n holds n * 16 + x + 4 y
    Words faces(96);
    for (unsigned n = 0; n < 6; n++)
        for (unsigned y = 0; y < 4; y++)
            for (unsigned x = 0; x < 4; x++)
                faces[n * 16 + ((y & 1) | (x & 1) << 1 | (y & 2) << 1 | (x & 2) << 2)] = n * 16 + x + 4 * y;
    TextureWords words = words_of(kCube, 0x0C, 4, 4, m.put(bytes_of(faces)));
    words[0] |= 15u << 17;
    const Texture& t = m.get(words);
    const auto read = [&](const Texture& from, float x, float y, float z) {
        float out[4][64];
        from.sample_cube(&x, &y, &z, nullptr, out, 1);
        return static_cast<int>(std::lround(out[0][0] * 255.0f));
    };
    // +x, -x, +y, -y, +z, -z: in each the pixel (0, 2)
    CHECK(read(t, 1, -0.25f, 0.75f) == 8 && read(t, -1, -0.25f, -0.75f) == 24 && read(t, -0.75f, 1, 0.25f) == 40);
    CHECK(read(t, -0.75f, -1, -0.25f) == 56 && read(t, -0.75f, -0.25f, 1) == 72 && read(t, 0.75f, -0.25f, -1) == 88);
    CHECK(read(t, 2, -2 * 0.75f, -2 * 0.75f) == 15);
    // The quotient has 16 bits after the point: this one is still a quarter of the face
    CHECK(read(t, -0.500005f, 0, 1) == 73 && read(t, -0.50002f, 0, 1) == 72);
    float u = 0, out[4][64];
    CHECK(throws<GpuUnknown>([&] { t.sample(&u, &u, nullptr, out, 1); }));
    TextureCache none;
    TextureWords flat = words_of(kLinear, 0x0C, 8, 1, m.put(Raw(32)));
    const Texture& two_ways = m.get(flat);
    CHECK(throws<GpuUnknown>([&] { read(two_ways, 1, 0, 0); }));
    // With a count of copies (here: none but itself) a face has room for all of them down to
    // 1 x 1, up to the next 2 KiB for large enough ones: 8 bits and 32 x 32 are 2 KiB apart
    Raw apart(6 * 2048);
    for (unsigned n = 0; n < 6; n++)
        apart[n * 2048] = static_cast<std::uint8_t>(n + 1);
    const Texture& large = m.get(words_of(kCube, 0x00, 32, 32, m.put(apart)));
    CHECK(large.face(1).pixel(0, 0) == 2 && large.face(5).pixel(0, 0) == 6);
    // and 16 bits and 8 x 8 (172 bytes of levels) are just 172 apart
    Raw close(6 * 172);
    close[172] = 9;
    CHECK(m.get(words_of(kCube, 0x07, 8, 8, m.put(close))).face(1).pixel(0, 0) == 9);
    // Of any size: stored as the powers of 2 that hold it
    Raw any(6 * 256);
    any[256] = 7;
    TextureWords arbitrary = words_of(kCubeArbitrary, 0x0C, 6, 6, m.put(any));
    arbitrary[0] |= 15u << 17;
    CHECK(m.get(arbitrary).face(1).pixel(0, 0) == 7);
    words[0] &= ~(7u << 6);
    CHECK(stops(m, words));  // a cube map clamps
}

void gpu_texture_borders() {
    Memory m;
    // 2 x 2 with a border: 52 corner pixels, 12 of edges, then the picture. Every pixel is its number.
    const std::uint32_t at = counting(m, 68);
    const auto words = [&](std::uint32_t mode_u, std::uint32_t mode_v, std::uint32_t smooth = 0) {
        TextureWords w = words_of(kSwizzled, 0x0C, 2, 2, at);
        w[0] |= mode_u << 6 | mode_v << 3 | smooth;
        return w;
    };
    const auto read = [&](const Texture& t, float u, float v) {
        float out[4][64];
        t.sample(&u, &v, nullptr, out, 1);
        return out[0][0] * 255.0f;
    };
    const Texture& full = m.get(words(5, 5));
    CHECK(full.pixel(0, 0) == 64 && full.pixel(1, 0) == 66 && full.pixel(0, 1) == 65);
    CHECK(near(read(full, 0.25f, 0.25f), 64) && near(read(full, -5, 0.25f), 58) && near(read(full, 5, 0.75f), 61));
    CHECK(near(read(full, 0.25f, 5), 56) && near(read(full, 0.75f, -5), 63));
    CHECK(near(read(full, -5, -5), 4) && near(read(full, 5, -5), 5) && near(read(full, -5, 5), 6) && near(read(full, 5, 5), 7));
    // Eight places at once read the same
    float u[8], v[8], out[4][64];
    for (unsigned n = 0; n < 8; n++)
        u[n] = -5, v[n] = 0.25f;
    full.sample(u, v, nullptr, out, 8);
    CHECK(near(out[0][7] * 255.0f, 58));
    // Half of the border at the most: between the edge and the picture
    const Texture& half = m.get(words(7, 7, 0x1000));
    CHECK(near(read(half, -5, 0.25f), (58 + 64) / 2.0f));
    // Only where pixels are mixed: the nearest one is always one of the picture
    CHECK(read(m.get(words(7, 7)), -5, 0.25f) == 64 && read(m.get(words(7, 7)), 5, 5) == 67);
    // Left out: these two clamp and repeat, and the picture still lies behind the border
    CHECK(near(read(m.get(words(6, 6)), -5, 0.25f), 64) && near(read(m.get(words(4, 4)), 1.25f, 0.25f), 64));
    CHECK(near(read(m.get(words(5, 4)), -5, 1.25f), 58));
    CHECK(stops(m, words(5, 2)));
    TextureWords linear = words(5, 5);
    linear[1] = 3u << 29 | 0x0Cu << 24 | 1u << 12 | 1;
    CHECK(stops(m, linear));
    TextureWords indexed = words(5, 5);
    indexed[1] = 0x15u << 24 | 1u << 16 | 1;
    indexed[0] |= 0x8000'0000;
    CHECK(stops(m, indexed));
}
}  // namespace

void register_gpu_texture_tests(std::map<std::string, std::function<void()>>& tests) {
    tests["gpu_texture_numbers"] = gpu_texture_numbers;
    tests["gpu_texture_as_they_are"] = gpu_texture_as_they_are;
    tests["gpu_texture_mixing"] = gpu_texture_mixing;
    tests["gpu_texture_levels_of_floats"] = gpu_texture_levels_of_floats;
    tests["gpu_texture_gamma"] = gpu_texture_gamma;
    tests["gpu_texture_queries"] = gpu_texture_queries;
    tests["gpu_texture_blocks"] = gpu_texture_blocks;
    tests["gpu_texture_pvrt"] = gpu_texture_pvrt;
    tests["gpu_texture_pvrt_second"] = gpu_texture_pvrt_second;
    tests["gpu_yuv_lines"] = gpu_yuv_lines;
    tests["gpu_texture_yuv"] = gpu_texture_yuv;
    tests["gpu_texture_copies"] = gpu_texture_copies;
    tests["gpu_texture_cubes"] = gpu_texture_cubes;
    tests["gpu_texture_borders"] = gpu_texture_borders;
}
