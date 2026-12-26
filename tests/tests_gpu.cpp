// The GPU: its memory, small programs, textures and queues. docs/hardware/gpu.md.
#include <atomic>
#include <cmath>
#include <cstring>
#include <random>

#include "core/ram_gate.h"
#include "hw/gpu/gpu_queues.h"
#include "hw/gpu/kept_tiles.h"
#include "hw/gpu/lanes.h"
#include "hw/gpu/pds.h"
#include "hw/gpu/programs.h"
#include "hw/gpu/sgx.h"
#include "hw/gpu/texture.h"
#include "hw/gpu/workers.h"
#include "gpu_world.h"
#include "test_util.h"

using namespace vitaemu;
using namespace gpu_test;

namespace {
void gpu_view() {
    World w;
    GpuView view = w.view();
    const Words words{1, 2, 3, 4};
    w.memory().write(kGpu + 0x1FF8, words.data(), 16);  // over the end of a page
    CHECK((view.words<4>(kGpu + 0x1FF8) == std::array<std::uint32_t, 4>{1, 2, 3, 4}));
    w.bus.write(kData + 0x2004, 4, 5);
    CHECK(view.word(kGpu + 0x2004) == 5);
    CHECK(throws<GpuFault>([&] { view.word(0x7000'0000); }));
    CHECK(w.bus.ram(kDram, 0x50'0000) && !w.bus.ram(kDram, 0x50'0001) && !w.bus.ram(0, 4));
}
// A program is known again by its words, wherever they lie.
void gpu_programs_known() {
    World w;
    ProgramCache programs;
    UsseMachine machine;
    const auto get = [&](std::uint32_t name, bool secondary = false) {
        GpuView view = w.view();
        return programs.get(view, w.bases, name, secondary);
    };
    // The first phase names where the second one is, counted from the code base
    const auto phases = [&](std::uint32_t second, unsigned from) { return w.shader({{0xFA44'0000, second}, show(0, from), {0xF804'0140, 0}}); };
    const std::uint32_t name = w.shader({kStart, show(0, 2), kEnd});
    const ProgramCache::Known first = get(name);
    CHECK(first.program->instructions.size() == 1 && get(name).number == first.number && get(name).program == first.program);
    const std::uint32_t copy = w.shader({kStart, show(0, 2), kEnd}), other = w.shader({kStart, show(0, 4), kEnd});
    CHECK(get(copy).number == first.number && get(other).number != first.number && get(name).number == first.number);
    CHECK(get(name, true).number != first.number);
    allow_eights(false);
    const bool plain = get(name).program->eights.empty();
    allow_eights(true);
    CHECK(plain && (!eights() || !get(name).program->eights.empty()));
    // Other words at the same place
    const auto [high, low] = show(0, 4);
    const std::uint32_t words[2] = {low, high};
    w.memory().write(kCode + ((name >> 4) << 3) + 8, words, 8);
    CHECK(get(name).number == get(other).number && get(copy).number == first.number);
    // The same first phase, and a second one that differs
    const std::uint32_t last = w.shader({kStart, show(4, 0), kEnd}), at = (last >> 4);
    const std::uint32_t two = phases(at, 2);
    const ProgramCache::Known both = get(two);
    CHECK(get(two).number == both.number);
    const auto [high2, low2] = show(4, 6);
    const std::uint32_t words2[2] = {low2, high2};
    w.memory().write(kCode + (at << 3) + 8, words2, 8);
    CHECK(get(two).number != both.number);
    // The first phase at another place: the second one is still where it was, and not as far away.
    // What lies as far away there are the words that the second one had before.
    const std::uint32_t second = w.shader({kStart, show(4, 0), kEnd}) >> 4, decoy = w.shader({kStart, show(4, 0), kEnd}) >> 4;
    const std::uint32_t here = phases(second, 6), there = phases(second, 6);
    CHECK((there >> 4) - (here >> 4) == decoy - second);
    const ProgramCache::Known before = get(here);
    w.memory().write(kCode + (second << 3) + 8, words2, 8);
    CHECK(get(there).number != before.number);
    // The program that is known is longer than the memory: this one ends before
    const std::uint32_t end = 0x3F'FFF0;
    std::vector<std::array<std::uint32_t, 2>> code{kStart, show(0, 2), show(4, 6), kEnd};
    get(w.shader(code));
    code = {kStart, kEnd};
    w.code = kGpu + end;
    CHECK(get(w.shader(code)).program->instructions.empty());
    // What becomes of it with these uniforms
    UsseMachine::Uniforms uniforms{};
    const ProgramCache::Known known = get(other), once = programs.settled(known, uniforms, machine);
    CHECK(programs.settled(known, uniforms, machine).program == once.program && once.number != known.number);
    CHECK(programs.settled(first, uniforms, machine).number != once.number);
    uniforms.back() = 1;
    CHECK(programs.settled(known, uniforms, machine).number != once.number);
    for (unsigned n = 0; n < 1000; n++)
        programs.next_scene();
    uniforms.back() = 0;
    CHECK(programs.settled(known, uniforms, machine).number != once.number && get(other).number != known.number);
}
void gpu_kept_tiles() {
    KeptTiles tiles;
    std::uint64_t now = 0;
    const auto words = [](std::uint32_t n, std::size_t size = 100) {
        Words out(size, 7);
        out[size / 2] = n;
        return out;
    };
    const auto keep = [&](std::uint32_t n) {
        CHECK(!tiles.find(words(n), ++now) && !tiles.wanted());  // the first time it is only noted
        CHECK(!tiles.find(words(n), ++now) && tiles.wanted());
        tiles.keep(words(n), Words{n, n + 1});
    };
    for (std::uint32_t n = 0; n < 8; n++)
        keep(n);
    for (std::uint32_t n = 0; n < 8; n++) {
        const std::uint32_t* const colours = tiles.find(words(n), ++now);
        CHECK(colours && colours[0] == n && colours[1] == n + 1);
    }
    CHECK(tiles.find(words(0), ++now));
    keep(8);  // in place of 1, which nobody has asked for in the longest time
    CHECK(tiles.find(words(0), ++now) && tiles.find(words(2), ++now) && tiles.find(words(8), ++now) && !tiles.find(words(1), ++now));
    // Other words with the same hash are other words, and take the place
    KeptTiles same;
    CHECK(!same.find(5, words(1), 1) && !same.find(5, words(1), 2) && same.wanted());
    same.keep(words(1), Words{1});
    CHECK(same.find(5, words(1), 3) && !same.find(5, words(2), 4) && same.wanted());
    same.keep(words(2), Words{2});
    CHECK(*same.find(5, words(2), 5) == 2 && !same.find(5, words(2, 50), 6) && !same.find(5, words(1), 7));
    // Each bit of the words counts for the hash, and how many there are
    for (const std::size_t size : {1u, 31u, 32u, 33u, 75u}) {
        const std::uint64_t hash = hash_of(Words(size, 7));
        CHECK(hash != hash_of(Words(size + 1, 7)) && hash != hash_of(Words(size + 32, 7)));
        for (std::size_t n = 0; n < size; n++)
            for (unsigned bit = 0; bit < 32; bit++) {
                Words changed(size, 7);
                changed[n] ^= 1u << bit;
                CHECK(hash_of(changed) != hash);
            }
    }
}
void gpu_workers() {
    for (const unsigned count : {1u, 4u}) {
        Workers workers(count);
        CHECK(workers.count() == count);
        for (const std::size_t jobs : {std::size_t{0}, std::size_t{1}, std::size_t{1000}}) {
            std::vector<std::atomic<int>> done(jobs);
            workers.run(jobs, [&](unsigned worker, std::size_t n) {
                CHECK(worker < count);
                done[n]++;
            });
            for (const auto& times : done)
                CHECK(times == 1);
        }
        // The first that failed, whichever failed first.
        std::string what;
        try {
            workers.run(500, [](unsigned, std::size_t n) {
                if (n >= 100)
                    throw std::runtime_error(std::to_string(n));
            });
        } catch (const std::runtime_error& e) {
            what = e.what();
        }
        CHECK(what == "100");
        // Many short lists one after the other: who comes late takes nothing of the next
        for (std::size_t round = 0; round < 5000; round++) {
            std::array<std::atomic<int>, 7> done{};
            workers.run(round % 7, [&, round](unsigned, std::size_t n) { done[n] += static_cast<int>(round); });
            for (std::size_t n = 0; n < 7; n++)
                CHECK(done[n] == (n < round % 7 ? static_cast<int>(round) : 0));
        }
    }
}

void gpu_pds() {
    World w;
    // A load and a shader; then what fetches for a pixel.
    const auto once = w.small({kGpu, 0x0203, 0, 0, 0x1230, 2, 0, 0}, {0x0700'0103, 0x0704'0185});
    GpuView view = w.view();
    PdsProgram program = read_pds(view, once.at, once.size);
    CHECK(program.loads.size() == 1 && program.loads[0].at == kGpu && program.loads[0].words == 4 && program.loads[0].reg == 2);
    CHECK(program.has_shader && program.shader == 0x1230 && program.inputs.empty());

    const auto pixel = w.small({0x0E40'0900, 0, 0, 0, 1, 2, 3, 4}, {0x0700'0012, 0x0704'1024, 0x0700'0185});
    program = read_pds(view, pixel.at, pixel.size);
    CHECK(program.inputs.size() == 1 && program.inputs[0].iterator == 0x0E40'0900 && program.inputs[0].value_registers == 2 &&
          program.inputs[0].texture_registers == 1);
    CHECK(program.inputs[0].textured && program.inputs[0].format == 2 && (program.inputs[0].texture == TextureWords{1, 2, 3, 4}));

    const auto vertex = w.small({kGpu + 8, 0x0402, 12, 20}, {0x6780'0270, 0x2F01'81A3});
    program = read_pds(view, vertex.at, vertex.size);
    CHECK(program.loads.size() == 1 && program.loads[0].stride == 20 && program.loads[0].words == 3 && program.loads[0].reg == 4);

    // The same for numbers of 32 bits, in two halves
    const auto wide = w.small({kGpu + 8, 0x0402, 12, 20}, {0x6780'0270, 0x6781'0230, 0xF730'1030, 0x4760'6070, 0x2F01'81A3});
    program = read_pds(view, wide.at, wide.size);
    CHECK(program.loads.size() == 1 && program.loads[0].stride == 20 && program.loads[0].words == 3 && !program.loads[0].by_copy);

    for (const Words& bad : {Words{0x6780'0070, 0x6781'0030, 0x2F01'81A3}, Words{0x6780'0070, 0x6781'0230}, Words{0x6781'0030}, Words{0x9000'0000}, Words{0x0700'0009}, Words{0x0704'0103}, Words{0x0700'0004}}) {
        const auto unknown = w.small({0, 0, 0, 0}, bad);
        CHECK(throws<GpuUnknown>([&] { read_pds(view, unknown.at, unknown.size); }));
    }
}
// The words of a texture: its type, format, size, address and the order of its channels.
TextureWords texture_words(std::uint32_t type, std::uint32_t format, unsigned width, unsigned height, std::uint32_t at, std::uint32_t swizzle = 0) {
    const std::uint32_t size = type == 0 ? static_cast<std::uint32_t>(std::countr_zero(width)) << 16 | static_cast<std::uint32_t>(std::countr_zero(height))
                                         : (width - 1) << 12 | (height - 1);
    return {format & 0x80 ? 0x8000'0000 : 0, type << 29 | (format & 0x1F) << 24 | size, at, 0x8000'0000 | swizzle << 28};
}

void gpu_texture_layouts() {
    World w;
    GpuView view = w.view();
    TextureCache cache;
    Words pixels(64 * 64);
    for (std::uint32_t n = 0; n < pixels.size(); n++)
        pixels[n] = 0xFF00'0000 | n;
    const std::uint32_t at = w.put(pixels);
    const Texture& linear = cache.get(view, texture_words(3, 0x0C, 60, 10, at));  // lines of 64
    CHECK(linear.width == 60 && linear.height == 10 && linear.pixel(5, 3) == pixels[3 * 64 + 5]);
    const Texture& tiled = cache.get(view, texture_words(4, 0x0C, 64, 64, at));
    CHECK(tiled.pixel(33, 34) == pixels[3 * 1024 + 2 * 32 + 1]);
    const Texture& swizzled = cache.get(view, texture_words(0, 0x0C, 16, 4, at));
    CHECK(swizzled.width == 16 && swizzled.height == 4);
    CHECK(swizzled.pixel(0, 1) == pixels[1] && swizzled.pixel(1, 0) == pixels[2] && swizzled.pixel(2, 3) == pixels[13] && swizzled.pixel(4, 0) == pixels[16]);
    // The same words give the same texture until the memory changes, which is looked at once a scene.
    w.memory().set_word(at + 4, 7);
    CHECK(cache.get(view, texture_words(3, 0x0C, 60, 10, at)).pixel(1, 0) == pixels[1]);
    cache.next_scene();
    CHECK(cache.get(view, texture_words(3, 0x0C, 60, 10, at)).pixel(1, 0) == 7);
}

void gpu_texture_formats() {
    World w;
    GpuView view = w.view();
    const auto first = [&](std::uint32_t format, std::uint32_t swizzle, const Words& data) {
        TextureCache cache;
        return cache.get(view, texture_words(3, format, 8, 4, w.put(data), swizzle)).pixel(0, 0);
    };
    Words data(64, 0);
    data[0] = 0x4433'2211;
    CHECK(first(0x0C, 0, data) == 0x4433'2211 && first(0x0C, 1, data) == 0x4411'2233 && first(0x0C, 4, data) == 0xFF33'2211);
    CHECK(first(0x00, 7, data) == 0x11FF'FFFF && first(0x00, 3, data) == 0x1111'1111 && first(0x07, 2, data) == 0x2211'1111);
    data[0] = 0xF81F;
    CHECK(first(0x05, 0, data) == 0xFFFF'00FF);
    data[0] = 0x4321;
    CHECK(first(0x02, 0, data) == 0x4433'2211);
    // A block of 4 x 4: red and blue, and two between them
    data[0] = 0x001F'F800;
    data[1] = 0xE4;  // the first four pixels take one each
    TextureCache cache;
    const Texture& t = cache.get(view, texture_words(3, 0x85, 8, 4, w.put(data)));
    CHECK(t.pixel(0, 0) == 0xFF00'00FF && t.pixel(1, 0) == 0xFFFF'0000 && t.pixel(2, 0) == 0xFF55'00AA && t.pixel(3, 0) == 0xFFAA'0055);
    CHECK(throws<GpuUnknown>([&] { first(0x16, 0, data); }));

    // 16-bit floats: 1, 2, -0.5 and 0.25, and between two pixels of them
    using Four = std::array<float, 4>;
    data = Words(64, 0);
    data[0] = 0x4000'3C00;
    data[1] = 0x3400'B800;
    const auto floats = [&](std::uint32_t format, std::uint32_t swizzle, float u) {
        TextureCache kept;
        TextureWords words = texture_words(3, format, 8, 4, w.put(data), swizzle);
        words[0] |= u > 0.1f ? 0x1000 : 0;  // smooth
        float out[4][64];
        const float v = 0.125f;
        kept.get(view, words).sample(&u, &v, nullptr, out, 1);
        return Four{out[0][0], out[1][0], out[2][0], out[3][0]};
    };
    CHECK(floats(0x1B, 0, 0) == (Four{1, 2, -0.5f, 0.25f}) && floats(0x1B, 1, 0) == (Four{-0.5f, 2, 1, 0.25f}));
    CHECK(floats(0x1B, 2, 0) == (Four{0.25f, -0.5f, 2, 1}) && floats(0x1B, 3, 0) == (Four{2, -0.5f, 0.25f, 1}) && floats(0x1B, 6, 0) == (Four{0.25f, -0.5f, 2, 1}));
    CHECK(floats(0x1B, 0, 0.125f) == (Four{0.5f, 1, -0.25f, 0.125f}));
    CHECK(floats(0x0B, 0, 0) == (Four{1, 0, 0, 0}) && floats(0x0B, 2, 0) == (Four{1, 1, 1, 1}) && floats(0x0B, 4, 0) == (Four{1, 1, 1, 0}) && floats(0x0B, 6, 0) == (Four{0, 0, 0, 1}));
}

void gpu_texture_planes() {
    World w;
    GpuView view = w.view();
    // 16 x 4: Y is 100, 101 and so on; Cb is 128 and 130 for the first squares, Cr is 128, 128, 138.
    Bytes data(16 * 4 * 3 / 2, 128);
    for (unsigned n = 0; n < 64; n++)
        data[n] = static_cast<std::uint8_t>(100 + n);
    data[64 + 1] = 130;
    data[64 + 16 + 2] = 138;
    Words words(data.size() / 4);
    for (std::size_t n = 0; n < words.size(); n++)
        words[n] = rd32(data, 4 * n);
    const std::uint32_t at = w.put(words);
    TextureCache cache;
    CHECK(throws<GpuUnknown>([&] { cache.get(view, texture_words(3, 0x91, 16, 4, at)); }));
    // Red Y + 2 Cr, green Y - Cr, blue Y + 2 Cb, with 128 as the middle; the second one only has Y.
    const auto two = [](int low, int high, unsigned bits) { return (static_cast<std::uint32_t>(low) & ((1u << bits) - 1)) | (static_cast<std::uint32_t>(high) & ((1u << bits) - 1)) << 16; };
    cache.conversions = {{{two(512, 512, 12), two(512, 0, 12), two(0, 1024, 12), two(1024, -512, 12), two(0, -512, 13), two(256, -512, 13)},
                          {two(512, 512, 12), two(512, 0, 12), 0, 0, 0, 0}}};
    const Texture& t = cache.get(view, texture_words(3, 0x91, 16, 4, at));
    CHECK(t.pixel(0, 0) == 0xFF64'6464 && t.pixel(1, 1) == 0xFF75'7575);
    CHECK(t.pixel(2, 0) == 0xFF6A'6666 && t.pixel(3, 1) == 0xFF7B'7777 && t.pixel(2, 2) == 0xFF86'8686);
    CHECK(t.pixel(4, 0) == 0xFF68'5E7C);
    CHECK(cache.get(view, texture_words(3, 0x91, 16, 4, at, 1)).pixel(4, 0) == 0xFF7C'6868);
    CHECK(cache.get(view, texture_words(3, 0x91, 16, 4, at, 2)).pixel(4, 0) == 0xFF68'6868);
    cache.conversions[0] = cache.conversions[1];
    CHECK(cache.get(view, texture_words(3, 0x91, 16, 4, at)).pixel(4, 0) == 0xFF68'6868);
    CHECK(throws<GpuUnknown>([&] { cache.get(view, texture_words(3, 0x91, 8, 4, at)); }));
}

void gpu_texture_sampling() {
    Texture t;
    t.width = t.height = 2;
    t.pixels = {0, 255, 255, 0};  // red, in a chequered pattern
    float out[4][64];
    const float u[4] = {0.25f, 0.75f, 0.5f, 1.25f}, v[4] = {0.25f, 0.25f, 0.5f, 0.25f};
    t.sample(u, v, nullptr, out, 4);
    CHECK(out[0][0] == 0.0f && out[0][1] == 1.0f && out[0][2] == 0.0f && out[0][3] == 0.0f);
    t.smooth_large = true;
    t.u = Texture::Outside::Clamp;
    t.sample(u, v, nullptr, out, 4);
    CHECK(out[0][0] == 0.0f && out[0][1] == 1.0f && out[0][2] == 128.0f / 255.0f && out[0][3] == 1.0f);
}

// Eight pixels at once are the same as each alone, wherever they are and whatever is outside.
void gpu_texture_eight_agree() {
    using Outside = Texture::Outside;
    std::mt19937 random(1);
    float u[64], v[64], levels[64], many[4][64], one[4][64];
    for (const auto& [width, height] : {std::pair{8u, 4u}, std::pair{5u, 3u}, std::pair{1u, 1u}, std::pair{960u, 544u}})
        for (const Outside outside : {Outside::Repeat, Outside::Mirror, Outside::Clamp, Outside::MirrorOnce})
            for (unsigned kind = 0; kind < 8; kind++) {
                Texture t;
                t.width = width, t.height = height;
                t.u = outside, t.v = kind & 4 ? Outside::Clamp : outside;
                t.kind = kind != 7 ? Texture::Kind::Whole : outside == Outside::Clamp ? Texture::Kind::Halves : outside == Outside::Mirror ? Texture::Kind::Words : t.kind;
                t.most = {kind == 7 ? 127.0f : 255.0f, 255.0f, 255.0f, 255.0f};
                t.smooth_large = kind & 1, t.smooth_small = kind & 2;
                for (unsigned n = 0; n < width * height; n++)
                    if (kind == 7)
                        t.floats.push_back({static_cast<float>(random() % 1000) - 500.0f, 1.0f, -0.0f, static_cast<float>(n)});
                    else
                        t.pixels.push_back(static_cast<std::uint32_t>(random()));
                for (unsigned n = 0; n < 64; n++) {
                    u[n] = static_cast<float>(random() % 8000) / 1000.0f - 4.0f;
                    v[n] = static_cast<float>(random() % 8000) / 1000.0f - 4.0f;
                    levels[n] = n < 8 ? 1.0f : n < 16 ? -0.5f : n < 32 ? static_cast<float>(n % 2) : n < 40 ? 0.0f : n < 48 ? 1.0f / 128 : n < 56 ? 0.49f : -1.0f;
                }
                t.mixes = kind & 4;
                if (height == 4) {  // and with a copy at half the size
                    Texture half = t;
                    half.width = 4, half.height = 2;
                    half.pixels.resize(half.pixels.empty() ? 0 : 8), half.floats.resize(half.floats.empty() ? 0 : 8);
                    std::reverse(half.pixels.begin(), half.pixels.end()), std::reverse(half.floats.begin(), half.floats.end());
                    t.smaller = {half};
                }
                u[0] = NAN, v[1] = NAN, u[2] = INFINITY, v[3] = -INFINITY, u[4] = 1e9f, v[5] = -1e9f, u[6] = 1.0f, u[7] = -1.0f, u[8] = 0.0f, v[9] = -0.0f, u[10] = 0.5f;
                u[34] = NAN, v[35] = -1e9f;
                t.sample(u, v, levels, many, 64);
                for (unsigned n = 0; n < 64; n++) {
                    t.sample(u + n, v + n, levels + n, one, 1);
                    for (unsigned c = 0; c < 4; c++)
                        CHECK(bits(one[c][0]) == bits(many[c][n]));
                }
                // Read and made into registers in one, or in two steps
                using As = Texture::As;
                for (const As as : {As::Stored, As::Half, As::Float})
                    for (const Texture::Share share : {Texture::Share{1, {3}}, Texture::Share{2, {0, 3}}, Texture::Share{2, {1, 0}}, Texture::Share{}})
                        for (const float* const by : {static_cast<const float*>(nullptr), static_cast<const float*>(levels)}) {
                            if (as == As::Stored && kind == 7)
                                continue;
                            std::uint32_t at_once[4][64], apart[4][64];
                            for (const unsigned lanes : {64u, 21u}) {
                                t.sample(u, v, by, many, lanes);
                                const unsigned words = t.registers(as, share, many, apart, lanes);
                                CHECK(t.read(as, share, u, v, by, at_once, lanes) == words);
                                for (unsigned w = 0; w < words; w++)
                                    CHECK(std::equal(apart[w], apart[w] + lanes, at_once[w]));
                            }
                        }
            }
}

// A texture whose memory changed is taken apart anew, with its smaller copies and its palette.
void gpu_texture_changes() {
    World w;
    GpuView view = w.view();
    TextureCache cache;
    TextureWords words = texture_words(3, 0x0C, 8, 8, w.put(Words(64 + 32, 1)));
    words[0] |= 1 << 17;
    for (const std::uint32_t shade : {1u, 7u, 9u}) {
        for (std::uint32_t n = 0; n < 96; n++)
            w.memory().set_word((words[2] & ~3u) + 4 * n, shade + (n >= 64));
        cache.next_scene();
        const Texture& t = cache.get(view, words);
        CHECK(t.pixels == std::vector<std::uint32_t>(64, shade) && t.smaller.size() == 1);
        CHECK(t.smaller[0].pixels == std::vector<std::uint32_t>(16, shade + 1) && t.smaller[0].floats.empty() && t.smaller[0].width == 4);
    }
}

// A texture left to another thread, which has not come to it while many scenes were set up that
// do not use it: the cache forgets it, the picture that has it does not.
void gpu_texture_forgotten_meanwhile() {
    World w;
    GpuView view = w.view();
    const std::uint32_t at = w.put(Words(1024, 5), 4096);
    std::uint8_t* const page[] = {w.ram->bytes().data() + (kData - kDram) + (at - kGpu)};
    if (!ram_gate::inside(page[0]))
        return;  // a host without gates
    TextureCache cache;
    const TextureWords words = texture_words(3, 0x0C, 8, 8, at);
    cache.next_scene();
    ram_gate::close(page);
    TextureCache::Later later;
    later.picture = 1;
    const Texture& t = cache.get(view, words, &later);
    ram_gate::open(page);
    const std::vector<std::shared_ptr<const Texture>> held = cache.used();
    CHECK(held.size() == 1 && held[0].get() == &t);
    for (unsigned n = 0; n < 200; n++)
        cache.next_scene();
    CHECK(held[0].use_count() == 2);  // here and with what is to be loaded, but no longer in the cache
    std::vector<std::vector<std::uint32_t>> others(64, std::vector<std::uint32_t>(40, 0xFFFF'FFFF));  // where something lay that is gone
    later.load();
    CHECK(t.pixels == std::vector<std::uint32_t>(64, 5));
}

// A texture left to another thread, which fails there with its new memory half read: the next
// scene must not take it for one that is up to date.
void gpu_texture_failed_later() {
    World w;
    GpuView view = w.view();
    const std::uint32_t at = w.put(Words(1024, 1), 4096);
    std::uint8_t* const page[] = {w.ram->bytes().data() + (kData - kDram) + (at - kGpu)};
    if (!ram_gate::inside(page[0]))
        return;  // a host without gates
    TextureCache cache;
    const TextureWords words = texture_words(3, 0x0C, 8, 8, at);
    CHECK(cache.get(view, words).pixel(0, 0) == 1);
    w.memory().set_word(at, 7);
    cache.next_scene();
    ram_gate::close(page);
    TextureCache::Later later;
    later.picture = 1;
    cache.get(view, words, &later);
    ram_gate::open(page);
    CHECK(later.waiting.size() == 1);
    later.waiting[0].palette.size = SIZE_MAX;  // no memory for it: that is the one way to fail so late
    CHECK(throws<std::exception>([&] { later.load(); }));
    cache.next_scene();
    CHECK(cache.get(view, words).pixel(0, 0) == 7);
}

void gpu_texture_levels() {
    // 16 x 8 pixels and behind them their copies of 8 x 4, 4 x 2 and 2 x 1, each of one shade of red
    World w;
    GpuView view = w.view();
    const auto shades = [&](std::uint32_t type, std::uint32_t filters, unsigned count) {
        Words pixels;
        for (unsigned n = 0; n < count; n++) {
            const unsigned wide = type == 3 ? std::max(16u >> n, 8u) : 16u >> n;  // lines of at least 8
            pixels.resize(pixels.size() + wide * (8u >> n), 51 * (n + 1));
        }
        TextureWords words = texture_words(type, 0x0C, 16, 8, w.put(pixels));
        words[0] |= (count - 1) << 17 | filters;
        TextureCache cache;
        const Texture& t = cache.get(view, words);
        CHECK(t.asks_level() && t.smaller.size() == count - 1);
        const float at[6] = {0.5f, 0.5f, 0.5f, 0.5f, 0.5f, 0.5f}, levels[6] = {-1.0f, 0.0f, 0.40625f, 1.75f, 9.0f, NAN};
        float out[4][64];
        t.sample(at, at, levels, out, 6);
        std::array<int, 6> tenths{};  // of a level: 0 is the largest picture
        for (unsigned n = 0; n < 6; n++)
            tenths[n] = static_cast<int>(std::lround((out[0][n] * 5.0f - 1.0f) * 100.0f));
        return tenths;
    };
    constexpr std::uint32_t kNoBias = 31u << 21, kMixes = 0x200;
    for (const std::uint32_t type : {0u, 3u}) {
        CHECK((shades(type, kNoBias, 4) == std::array<int, 6>{0, 0, 0, 200, 300, 0}));
        CHECK((shades(type, kNoBias | kMixes, 4) == std::array<int, 6>{0, 0, 41, 175, 300, 0}));  // 26 and 48 steps of 64
    }
    CHECK(shades(0, kNoBias, 2)[4] == 100);

    // Which of the two filters: that for smaller ones from a level of -1/2 on, or of 0 if two
    // copies are mixed or the texture says that it has none
    const TextureWords pair = [&] {
        TextureWords words = texture_words(3, 0x0C, 8, 1, w.put({0, 255, 0, 255, 0, 255, 0, 255}));
        words[0] |= kNoBias | 0x400;
        return words;
    }();
    for (const std::uint32_t more : {0u, kMixes, 15u << 17})
        for (const unsigned count : {1u, 8u}) {
            const auto smooth = [&](float level) {
                TextureWords words = pair;
                words[0] |= more;
                TextureCache cache;
                float at[8], levels[8], out[4][64];
                std::fill_n(at, 8, 0.25f), std::fill_n(levels, 8, level);  // half way from one pixel to the next
                cache.get(view, words).sample(at, at, levels, out, count);
                return out[0][0] == 128.0f / 255.0f;
            };
            CHECK(smooth(2.0f) && smooth(0.0f) && smooth(1.0f / 128) && !smooth(-0.51f) && !smooth(NAN) && smooth(-0.5f) == !more && smooth(-1.0f / 64) == !more);
        }

    // How large it is shown: the longer of the ways to the next pixel and to the next line, and what is added
    Texture t;
    t.width = 16, t.height = 8;
    CHECK(t.level(1.0f / 16, 0, 0, 1.0f / 8) == 0.0f && t.level(1.0f / 16, 0, 0, 4.0f / 8) == 2.0f && t.level(2.0f / 16, 0, 0, 0) == 1.0f);
    // A slanted way counts as its longer part and half the shorter one, a number between two
    // powers of 2 lies as far between their logarithms, and what is below 1/64 is cut off.
    CHECK(t.level(3.0f / 16, 4.0f / 8, 0, 0) == 2.0f + 24.0f / 64 && t.level(0, 0, 3.0f / 16, 0) == 1.5f);
    CHECK(t.level(1.009f / 16, 0, 0, 0) == 0.0f && t.level(1.017f / 16, 0, 0, 0) == 1.0f / 64 && t.level(0, 0, 0, 0) <= -100.0f);
    // The places of three pixels are cut to 13 bits, and the smaller of two before the other is
    // taken from it; so is the shorter part of a way. As a dev kit has them, in steps of 1/64.
    Texture square;
    square.width = square.height = 256;
    const auto steps = [&](const float (&u)[3], const float (&v)[3]) { return static_cast<int>(square.level_between(u, v) * 64.0f); };
    CHECK(steps({1.30573249f, 1.39820623f, 0.336100608f}, {0.0361824036f, 0.0363731384f, 0.050655365f}) == 508);
    CHECK(steps({0.688750505f, 0.512100875f, 0.910887003f}, {0.0225563049f, 0.0228996277f, 0.0275688171f}) == 370);
    CHECK(steps({4.12165356f, 3.50155544f, 4.68967915f}, {2.35199356f, 2.36164474f, 2.3705864f}) == 464);
    CHECK(steps({1.86401618f, 1.85483599f, 1.79338551f}, {2.44412613f, 2.4551506f, 2.4610405f}) == 273);
    CHECK(steps({0.801922321f, 1.40141714f, 0.0870689154f}, {1.77817154f, 1.79499435f, 1.78623581f}) == 475);
    CHECK(square.level_between({0.5f, 0.5f, 0.5f}, {0.25f, 0.25f, 0.25f}) <= -100.0f && square.level_between({0, 1.0f / 256, 0}, {0, 0, -1.0f / 64}) == 2.0f);
    t.bias = 0.5f;
    CHECK(t.level(1.0f / 16, 0, 0, 0) == 0.5f);
    // A level that the program gives gets the same added. Without a mix of two it is the one below.
    t.mixes = true;
    CHECK(t.given_level(1.51f) == 2.0f && t.given_level(1.24f) == 1.0f + 47.0f / 64);
    t.mixes = false;
    CHECK(t.given_level(1.24f) == 1.0f && t.given_level(1.5f) == 2.0f);

    const auto stops = [&](std::uint32_t type, unsigned width, std::uint32_t more, std::uint32_t last) {
        TextureWords words = texture_words(type, 0x0C, width, 8, w.put(Words(4096)));
        words[0] |= more, words[3] |= last;
        TextureCache cache;
        return throws<GpuUnknown>([&] { cache.get(view, words); });
    };
    CHECK(!stops(3, 20, 15 << 17, 0) && !stops(3, 16, 1 << 17, 0) && !stops(3, 20, 1 << 17, 0) && stops(4, 32, 1 << 17, 0) && stops(3, 16, 5 << 17, 0) && !stops(3, 16, 1 << 17, 0x0400'0000));
}

// The registers, and the commands that the driver gives to the program that does not run here.
void gpu_microkernel() {
    World w;
    Diagnostics diag;
    Picoseconds now = 0;
    Scheduler scheduler;
    Sgx gpu(w.bus, diag, scheduler, [&] { return now; });
    bool line = false;
    gpu.on_interrupt = [&](bool level) { line = level; };
    GpuMemory memory = w.memory();
    const std::uint32_t host = w.put(Words(16)), ring = w.put(Words(2)), commands = w.put(Words(8 * 256));
    const std::uint32_t control = w.put(Words(64)), program = w.put({0, 0, 0, 0, control});
    memory.set_word(control + 0x04, host);
    memory.set_word(control + 0x08, ring);
    memory.set_word(control + 0xB4, commands);
    gpu.write(0xC84, 4, kDirectory);
    gpu.write(0xA68, 4, program);
    CHECK(gpu.read(0xB10, 4) == 0);
    for (Addr core = 1; core < 6; core++)
        CHECK(gpu.read(core * 0x4000 + 8, 4) == 0);  // no clock is on, asked before the power goes
    gpu.write(0x8AC0, 4, 1);
    now = 5'000'000'000;
    CHECK(memory.word(host) == 1 && gpu.read(0xB10, 4) == 5 && !diag.stopped());
    // Two commands: to forget a context, and to go idle
    memory.set_word(commands, 0x113);
    memory.set_word(commands + 32, 0x08A);
    memory.set_word(commands + 32 + 12, 2);
    memory.set_word(ring, 2);
    gpu.write(0x8AC8, 4, 1);
    CHECK(memory.word(ring + 4) == 2 && memory.word(host + 8) == 1 && memory.word(host + 4) == 4 && !diag.stopped() && !line);
    CHECK(throws<UnmappedOffset>([&] { (void)gpu.read(0x018, 4); }) && throws<UnmappedOffset>([&] { gpu.write(0xC84, 2, 0); }));
    memory.set_word(commands + 64, 0x7);
    memory.set_word(ring, 3);
    gpu.write(0x8AC8, 4, 1);
    CHECK(diag.stopped() && diag.report().kind == "gpu" && memory.word(ring + 4) == 2);
}

// A scene waits for what it reads, and the next scene of its target waits for it.
void gpu_queue_order() {
    // A command with what no kick of the library has, or with more than there is room for, stops.
    for (const auto& [word, value] : {std::pair{1u, 0x83u}, {1u, 0x4003u}, {8u, 0x1u}, {8u, 0x1000u}, {23u, 33u}, {24u, 5u}, {33u, 9u}, {21u, 13u}}) {
        World w;
        GpuMemory memory = w.memory();
        GpuQueues queues(w.bus);
        const std::uint32_t pointers = w.put(Words(2)), ring = w.put(Words(2 * 256)), context = w.put({0, 0, static_cast<std::uint32_t>(kDirectory), ring, pointers});
        const std::uint32_t status = w.put(Words(1)), target = w.put(Words(33)), targets = w.put(Words(4));
        memory.set_word(target + 4 * 31, status);
        memory.set_word(target + 4 * 32, 0x10);
        Words c(256);
        c[0] = 1024, c[1] = 1 | 2, c[18] = targets, c[19] = target, c[22] = 1;
        c[word] = value;
        memory.write(ring, c.data(), 1024);
        queues.geometry(memory, context);
        CHECK(throws<GpuUnknown>([&] { queues.run(); }));
    }

    World w;
    GpuMemory memory = w.memory();
    GpuQueues queues(w.bus);
    std::vector<std::string> done;
    queues.on_geometry = [&](GpuMemory&, const GpuQueues::Geometry& c) { return done.push_back("geometry " + std::to_string(c[148])), 0; };
    queues.on_scene = [&](GpuMemory&, const GpuQueues::Geometry& c) { return done.push_back("scene " + std::to_string(c[148])), 0; };
    const std::uint32_t pointers = w.put(Words(2)), ring = w.put(Words(2 * 256)), context = w.put({0, 0, static_cast<std::uint32_t>(kDirectory), ring, pointers});
    const std::uint32_t source = w.put(Words(2)), status = w.put(Words(1)), target = w.put(Words(33)), targets = w.put(Words(4)), lock = w.put({1});
    Words details(66);
    details[65] = lock;
    const std::uint32_t details_at = w.put(details);
    memory.set_word(target + 4 * 31, status);
    memory.set_word(target + 4 * 32, 0x10);  // no scene is under way
    for (std::uint32_t n = 0; n < 2; n++) {
        Words c(256);
        c[0] = 1024;       // bytes
        c[1] = 1 | 2;      // the first of its scene, and the last
        c[16] = details_at;
        c[18] = targets;
        c[19] = target;
        c[22] = 1;
        c[148] = n;
        if (n == 0) {      // reads what has been written once
            c[33] = 1;
            c[34] = 0;
            c[36] = 1;
            c[37] = source;
        }
        memory.write(ring + 1024 * n, c.data(), 1024);
        queues.geometry(memory, context);
    }
    queues.run();
    CHECK((done == std::vector<std::string>{"geometry 0"}) && memory.word(lock) == 1);
    memory.set_word(source, 1);
    queues.run();
    CHECK((done == std::vector<std::string>{"geometry 0", "scene 0", "geometry 1", "scene 1"}));
    CHECK(memory.word(pointers + 4) == 2048 && memory.word(lock) == 0 && memory.word(status) == 1 && memory.word(target + 4 * 32) == 0x10);
}

}  // namespace

void register_gpu_tests(std::map<std::string, std::function<void()>>& tests) {
    tests["gpu_view"] = gpu_view;
    tests["gpu_workers"] = gpu_workers;
    tests["gpu_programs_known"] = gpu_programs_known;
    tests["gpu_kept_tiles"] = gpu_kept_tiles;
    tests["gpu_pds"] = gpu_pds;
    tests["gpu_texture_layouts"] = gpu_texture_layouts;
    tests["gpu_texture_formats"] = gpu_texture_formats;
    tests["gpu_texture_planes"] = gpu_texture_planes;
    tests["gpu_texture_sampling"] = gpu_texture_sampling;
    tests["gpu_texture_eight_agree"] = gpu_texture_eight_agree;
    tests["gpu_texture_changes"] = gpu_texture_changes;
    tests["gpu_texture_failed_later"] = gpu_texture_failed_later;
    tests["gpu_texture_forgotten_meanwhile"] = gpu_texture_forgotten_meanwhile;
    tests["gpu_texture_levels"] = gpu_texture_levels;
    tests["gpu_microkernel"] = gpu_microkernel;
    tests["gpu_queue_order"] = gpu_queue_order;
}
