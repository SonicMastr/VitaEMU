// Pictures that the GPU draws. docs/hardware/gpu.md.
#include <future>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <functional>
#include <random>
#include <thread>
#include <tuple>

#include "core/ram_gate.h"
#include "gpu_world.h"
#include "hw/gpu/colours.h"
#include "hw/gpu/lanes.h"
#include "hw/gpu/planes.h"
#include "hw/gpu/renderer.h"
#include "hw/gpu/texture.h"
#include "hw/gpu/usse.h"
#include "test_util.h"

using namespace vitaemu;
using namespace gpu_test;

namespace {
void gpu_picture() {
    Scene s;
    s.draw(sheet(-1, -1, 0, 1, 0, 1, 0, 0, 1), {0, 1, 2, 3}, 3);  // the left half red, as a strip
    s.draw(sheet(0, 0, 1, 1, 0, 0, 0, 1, 0.5f), {0, 1, 2, 2, 1, 3});  // the upper right quarter blue, by half
    s.render();
    for (unsigned y = 0; y < s.kHeight; y++)
        for (unsigned x = 0; x < s.kWidth; x++) {
            const std::uint32_t p = s.at(x, y);
            CHECK(p == (x < 40 ? 0xFF00'00FF : y < 24 ? 0xFF80'0000 : 0xFF00'0000));  // each pixel once, up to its edge
        }
    CHECK(s.memory().word(s.picture + 4 * s.kWidth * s.kHeight) != 0xFF00'0000);
    // Nothing is left of it for the next scene
    s.render();
    CHECK(s.at(0, 0) == 0xFF00'0000);
}

// Drawn on another thread, a picture is the same for whoever looks at it, however soon.
void gpu_picture_apart() {
    const auto scenes = [](bool apart) {
        Scene s;
        s.renderer.apart(apart);
        const std::uint32_t first = s.picture;
        std::vector<std::uint32_t> pictures, seen;
        for (unsigned n = 0; n < 40; n++) {  // more than may wait
            s.picture = n % 3 ? first : s.put(Words(Scene::kWidth * Scene::kHeight, 0), 4096);
            pictures.push_back(s.picture);
            const float edge = static_cast<float>(n) / 20.0f - 1.0f;
            s.draw(sheet(-1, -1, edge, 1, 0, 1, static_cast<float>(n % 5) / 4.0f, 0, 1), {0, 1, 2, 3}, 3);
            s.render();
            if (n % 4 == 0)
                seen.push_back(s.at(n, n));  // at once
            if (n % 8 == 1)
                CHECK(s.memory().word(s.picture + 4 * Scene::kWidth) >> 24 == 0xFF);
        }
        for (const std::uint32_t at : pictures)
            for (std::uint32_t n = 0; n < Scene::kWidth * Scene::kHeight; n++)
                seen.push_back(s.memory().word(at + 4 * n));
        return seen;
    };
    CHECK(scenes(false) == scenes(true));
}

// A texture that is still being drawn does not hold up whoever asks for the next picture.
void gpu_picture_apart_textures() {
    Scene s;
    s.renderer.apart(true);
    const std::uint32_t first = s.picture, second = s.put(Words(Scene::kWidth * Scene::kHeight, 0), 4096);
    s.put(Words(4, 0), 4096);  // what follows is in other pages
    std::vector<std::uint8_t*> pages;
    for (std::uint32_t at = first; at < first + 4 * Scene::kWidth * Scene::kHeight; at += ram_gate::kPage)
        pages.push_back(s.ram->bytes().data() + (kData - kDram) + (at - kGpu));
    if (!ram_gate::inside(pages[0]))
        return;  // a host without gates
    pages.pop_back();
    for (const bool red : {true, false}) {  // the second time the texture is known, and has changed
        s.picture = first;
        s.texture.clear();
        s.iterator = 0, s.iterate = 0x0700'0052, s.outputs = 8u << 24 | 0x1800, s.coordinates = 0;
        s.pixels = Scene().pixels;
        s.draw(sheet(-1, -1, 0, 1, 0, red ? 1.0f : 0.0f, red ? 0.0f : 1.0f, 0, 1), {0, 1, 2, 3}, 3);
        s.render();
        s.picture = second;
        s.texture = {2u << 6 | 2u << 3, 3u << 29 | 0x0Cu << 24 | (Scene::kWidth - 1) << 12 | (Scene::kHeight - 1), first, 0x8000'0000u};
        s.iterator = 0xF100, s.iterate = 0x0700'0002, s.outputs = 8u << 24 | 0x1000, s.coordinates = 7;
        s.pixels = {kStart, show(0, 0), kEnd};
        s.draw(corners({corner(-1, -1, 0, 1, 0, 1, 0, 1), corner(1, -1, 0, 1, 1, 1, 0, 1), corner(-1, 1, 0, 1, 0, 0, 0, 1), corner(1, 1, 0, 1, 1, 0, 0, 1)}), {0, 1, 2, 3}, 3);
        const Renderer::Command c = s.command();
        s.renderer.finish();
        ram_gate::close(pages);  // as if the first picture took for ever
        auto asked = std::async(std::launch::async, [&] {
            s.renderer.geometry(kDirectory, c, s.bases);
            s.renderer.scene(kDirectory, c, s.bases);
        });
        const bool at_once = asked.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
        if (at_once)  // what the texture has in open pages is taken as it was
            s.memory().set_word(first + 4 * (47 * Scene::kWidth + 70), 0xFFFF'FFFF);
        ram_gate::open(pages);
        asked.get();
        CHECK(at_once);
        CHECK(s.at(70, 47) == 0xFF00'0000);
        CHECK(s.at(5, 5) == (red ? 0xFF00'00FF : 0xFF00'FF00) && s.at(60, 5) == 0xFF00'0000);
        s.renderer.finish();
    }
}

// Small pictures are drawn on a thread of their own and get ahead of large ones, but not of those
// that they are made from, that are made from them, or that go to the same place.
void gpu_picture_apart_small() {
    constexpr unsigned kTargets = 6, kSmallWidth = 64;  // three of each kind; 64 x 48 are four tiles
    const auto texture = [](std::uint32_t at, unsigned width) { return Words{2u << 6 | 2u << 3, 3u << 29 | 0x0Cu << 24 | (width - 1) << 12 | (Scene::kHeight - 1), at, 0x8000'0000u}; };
    const auto scenes = [&](bool apart, std::uint32_t seed) {
        Scene s(2);
        s.renderer.apart(apart);
        std::uint32_t targets[kTargets];
        for (unsigned n = 0; n < kTargets; n++) {
            Words pixels(Scene::kWidth * Scene::kHeight);
            for (std::uint32_t p = 0; p < pixels.size(); p++)
                pixels[p] = 0xFF00'0000 | (n + 1) * (p * 0x0003'0107 & 0x3F'3F3F);
            targets[n] = s.put(pixels, 4096);
        }
        s.put(Words(4, 0), 4096);
        s.iterator = 0xF100, s.iterate = 0x0700'0002, s.outputs = 8u << 24 | 0x1000, s.coordinates = 7;
        s.pixels = {kStart, show(0, 0), kEnd};
        const std::uint32_t free = s.free, code = s.code;
        std::vector<std::uint32_t> seen;
        const auto random = [&](std::uint32_t below) { return (seed = seed * 1'103'515'245 + 12'345) / 65'536 % below; };
        const auto width = [](unsigned target) { return target < kTargets / 2 ? Scene::kWidth : kSmallWidth; };
        for (unsigned n = 0; n < 80; n++) {
            const unsigned to = random(kTargets), from = (to + 1 + random(kTargets - 1)) % kTargets, w = width(to);
            s.free = free + n % 20 * 0x4000, s.code = code + n % 20 * 0x400;
            s.picture = targets[to];
            s.stride = w, s.greatest = (w - 1) | (Scene::kHeight - 1) << 12;
            s.command_words[160] = s.greatest;
            s.texture = texture(targets[from], width(from));
            s.background = random(2) ? texture(targets[to], w) : Words{};  // or black
            for (unsigned layer = 0; layer < (to < kTargets / 2 ? 12u : 1u); layer++) {  // the large ones take long
                const float edge = static_cast<float>(random(16)) / 8.0f - 1.0f, u = static_cast<float>(random(8)) / 8.0f;
                s.draw(corners({corner(-1, -1, 0, 1, u, 1, 0, 1), corner(edge, -1, 0, 1, 1, 1, 0, 1), corner(-1, 1, 0, 1, u, 0, 0, 1), corner(edge, 1, 0, 1, 1, 0, 0, 1)}), {0, 1, 2, 3}, 3);
            }
            s.render();
            if (n % 9 == 0)
                seen.push_back(s.memory().word(targets[random(kTargets)] + 4 * random(kSmallWidth * Scene::kHeight)));
        }
        for (unsigned t = 0; t < kTargets; t++)
            for (std::uint32_t p = 0; p < width(t) * Scene::kHeight; p++)
                seen.push_back(s.memory().word(targets[t] + 4 * p));
        s.renderer.finish();
        return seen;
    };
    for (std::uint32_t seed = 1; seed <= 12; seed++)
        CHECK(scenes(false, seed) == scenes(true, seed));
    // A texture that a large picture still draws from, as it was, and that a small one needs as it is now
    Scene s(2);
    s.renderer.apart(true);
    const std::uint32_t large = s.put(Words(Scene::kWidth * Scene::kHeight, 0), 4096), shown = s.put(Words(kSmallWidth * Scene::kHeight, 0), 4096), other = s.put(Words(kSmallWidth * Scene::kHeight, 0), 4096);
    s.put(Words(4, 0), 4096);
    const auto coloured = s.pixels;
    const std::uint32_t free = s.free, code = s.code, iterator = s.iterator, iterate = s.iterate, outputs = s.outputs, coordinates = s.coordinates;
    const auto draw = [&](std::uint32_t to, unsigned w, unsigned layers, std::optional<float> red) {
        s.picture = to;
        s.stride = w, s.greatest = (w - 1) | (Scene::kHeight - 1) << 12;
        s.command_words[160] = s.greatest;
        if (red) {
            s.texture.clear();
            s.iterator = iterator, s.iterate = iterate, s.outputs = outputs, s.coordinates = coordinates, s.pixels = coloured;
        } else {
            s.texture = texture(shown, kSmallWidth);
            s.iterator = 0xF100, s.iterate = 0x0700'0002, s.outputs = 8u << 24 | 0x1000, s.coordinates = 7, s.pixels = {kStart, show(0, 0), kEnd};
        }
        for (unsigned layer = 0; layer < layers; layer++)
            if (red)
                s.draw(sheet(-1, -1, 1, 1, 0, *red, 1 - *red, 0, 1), {0, 1, 2, 3}, 3);
            else
                s.draw(corners({corner(-1, -1, 0, 1, 0, 1, 0, 1), corner(1, -1, 0, 1, 1, 1, 0, 1), corner(-1, 1, 0, 1, 0, 0, 0, 1), corner(1, 1, 0, 1, 1, 0, 0, 1)}), {0, 1, 2, 3}, 3);
        s.render();
    };
    for (unsigned n = 0; n < 12; n++) {
        const std::uint32_t before = n % 2 ? 0xFF00'FF00 : 0xFF00'00FF, after = before ^ 0x0000'FFFF;
        s.free = free, s.code = code;
        draw(shown, kSmallWidth, 1, n % 2 ? 0.0f : 1.0f);
        draw(other, kSmallWidth, 1, std::nullopt);
        s.renderer.finish();
        draw(large, Scene::kWidth, 600, std::nullopt);
        draw(shown, kSmallWidth, 60, n % 2 ? 1.0f : 0.0f);
        draw(other, kSmallWidth, 1, std::nullopt);
        CHECK(s.at(9, 9) == after);
        s.picture = large;
        s.stride = Scene::kWidth;
        for (const auto& [x, y] : {std::pair{3u, 3u}, std::pair{70u, 5u}, std::pair{40u, 40u}, std::pair{79u, 47u}})
            CHECK(s.at(x, y) == before);
        s.renderer.finish();
        // And one that a large picture has not even read when a small one is to draw over it
        s.free = free, s.code = code;
        draw(large, Scene::kWidth, 600, 0.5f);
        draw(shown, kSmallWidth, 60, n % 2 ? 0.0f : 1.0f);
        draw(large, Scene::kWidth, 1, std::nullopt);
        draw(shown, kSmallWidth, 1, n % 2 ? 1.0f : 0.0f);
        CHECK(s.at(9, 9) == after);
        s.picture = large;
        s.stride = Scene::kWidth;
        CHECK(s.at(3, 3) == before && s.at(60, 40) == before);
        s.renderer.finish();
    }
}

// More vertices than one thread takes: 960 squares of 2 x 2 pixels, each with its own colour.
void gpu_picture_many_vertices() {
    Scene s;
    Words vertices, indices;
    const auto shade = [](unsigned n) { return std::pair{n % 256, n / 256 * 60}; };
    for (unsigned n = 0; n < 960; n++) {
        const float x = static_cast<float>(n % 40) / 20.0f - 1.0f, y = 1.0f - static_cast<float>(n / 40) / 12.0f;
        const auto [red, green] = shade(n);
        const Words one = sheet(x, y - 1.0f / 12, x + 1.0f / 20, y, 0, static_cast<float>(red) / 255.0f, static_cast<float>(green) / 255.0f, 0, 1);
        vertices.insert(vertices.end(), one.begin(), one.end());
        for (const unsigned corner : {0u, 1u, 2u, 2u, 1u, 3u})
            indices.push_back(4 * n + corner);
    }
    Words pairs;  // two to a word
    for (std::size_t n = 0; n < indices.size(); n += 2)
        pairs.push_back(indices[n] | indices[n + 1] << 16);
    s.draw(vertices, indices);
    s.stream[s.stream.size() - 5] = s.put(pairs);
    s.stream[s.stream.size() - 4] = 0;
    s.render();
    for (unsigned n = 0; n < 960; n++) {
        const auto [red, green] = shade(n);
        CHECK(s.at(n % 40 * 2 + 1, n / 40 * 2) == (0xFF00'0000 | green << 8 | red));
    }
    // The first group that fails says how: here all from the 700th vertex on are in no memory.
    Scene other;
    other.draw(vertices, indices);
    const std::uint32_t fetch = (other.stream[other.stream.size() - 2] & 0x0FFF'FFFF) << 4, end = kGpu + 0x40'0000;
    other.memory().set_word(fetch, end - 700 * 32);
    CHECK(throws<GpuFault>([&] { other.render(); }));
}

// A texture that the vertices read, which changes from one picture to the next
void gpu_picture_vertex_texture() {
    Scene s;
    const std::uint32_t texel = s.put({0}, 4096);
    const std::uint32_t words = s.put({2u << 6 | 2u << 3, 3u << 29 | 0x0Cu << 24, texel, 0x8000'0000u});
    // pa4 to pa7: the texture at sa0, where pa4 and pa5 say
    s.corners_program.insert(s.corners_program.begin() + 1, op(0x1C, {{46, 3}, {42, 1}, {39, 1}, {34, 1}, {30, kSecondary}, {28, kPrimary}, {21, 4}, {14, 2}}));
    const auto draw = [&](std::uint32_t colour) {
        s.memory().set_word(texel, colour);
        const auto load = s.small({words, 3, 0, 0}, {0x0700'0103});
        s.stream = {0x4000'0000 | load.at >> 4, load.size << 27 | 0xE000};
        s.draw(sheet(-1, -1, 1, 1, 0, 0, 0, 0, 1), {0, 1, 2, 3}, 3);
    };
    for (const std::uint32_t colour : {0xFF00'00FFu, 0xFF00'FF00u}) {
        draw(colour);
        s.render();
        CHECK(s.at(9, 9) == colour);
    }
    // Also when the vertices of another picture come between
    draw(0xFFFF'0000);
    s.command_words = {{19, 2}};
    s.renderer.geometry(kDirectory, s.command(), s.bases);
    s.command_words.clear();
    draw(0xFF00'FFFF);
    s.render();
    CHECK(s.at(9, 9) == 0xFF00'FFFF);
}

// A register of a vertex that nothing is loaded into is 0, not what another program left there.
void gpu_picture_vertex_registers() {
    Scene s;
    const auto usual = s.corners_program;
    s.corners_program.insert(s.corners_program.begin() + 1, op(0x07, {{40, 5}, {35, 4}, {32, kPrimary}, {30, kPrimary}, {24, 15}, {18, 4}, {6, 2}}));  // pa8 to pa11 = pa4 to pa7
    s.draw(sheet(-1, -1, 1, 1, 0, 1, 0, 0, 1), {0, 1, 2, 3}, 3);
    s.corners_program = usual;
    s.corners_program[2] = op(0x07, {{40, 5}, {35, 4}, {32, 1}, {30, kPrimary}, {24, 15}, {18, 2}, {6, 4}});  // the colour is pa8 to pa11
    s.pixels = {kStart, {0x40A4'0C3D, 0xA01D'8002}};
    s.draw(sheet(0, -1, 1, 1, 0, 0, 1, 0, 1), {0, 1, 2, 3}, 3);
    s.render();
    CHECK(s.at(5, 5) == 0xFF00'00FF && s.at(60, 5) == 0);
}

// A program of one colour does not run at all: its triangle has the same pixels as that of a program that does.
void gpu_picture_one_colour() {
    for (const bool samples : {false, true}) {
        const auto drawn = [&](bool one) {
            Scene s;
            if (samples)
                s.samples = 0xC000'0000, s.places = 0xEAA6'2E62, s.mean = 0x40'0000;
            s.draw(sheet(-1, -1, 1, 1, 0, 1, 0, 0, 1), {0, 1, 2, 3}, 3);
            Words vertices;
            for (const auto& [x, y] : {std::pair{-0.9f, -0.8f}, std::pair{0.7f, -0.3f}, std::pair{-0.2f, 0.9f}}) {
                const Words c = corner(x, y, 0, 1, 0, 0, 0, 1);
                vertices.insert(vertices.end(), c.begin(), c.end());
            }
            if (one)  // 0 or 0xFF turned left by 24, and nothing comes in
                s.iterate = 0, s.pixels = {kStart, {0x5007'0609, 1u << 30 | 2u << 28 | 1u << 14 | 0x7F}};
            else  // the corners' colour
                s.iterator = 0x0ED0'A00F, s.iterate = 0x0700'0032, s.pixels = {kStart, {0x40A4'0C3D, 0xA01D'8002}};
            s.draw(vertices, {0, 1, 2});
            s.render();
            Words out;
            for (std::uint32_t n = 0; n < Scene::kWidth * Scene::kHeight; n++)
                out.push_back(s.memory().word(s.picture + 4 * n));
            return out;
        };
        const Words one = drawn(true);
        CHECK(one == drawn(false));
        const auto black = std::count(one.begin(), one.end(), 0xFF00'0000u), red = std::count(one.begin(), one.end(), 0xFF00'00FFu);
        CHECK(black > 500 && red > 500);
    }
}

// What a draw would need does not matter if none of its triangles is seen.
void gpu_picture_unseen_texture() {
    const auto draw = [](std::uint32_t cull) {
        Scene s;
        s.cull = cull;
        s.texture = {0x2000, 3u << 29 | 0x0Cu << 24, s.put({0}, 4096), 0x8000'0000u};  // no such filter
        s.iterator = 0xF100, s.iterate = 0x0700'0002, s.pixels = {kStart, show(0, 0), kEnd};
        s.outputs = 8u << 24 | 0x1000, s.coordinates = 7;
        s.draw(sheet(-1, -1, 1, 1, 0, 0, 0, 0, 1), {0, 1, 2});
        return throws<GpuUnknown>([&] { s.render(); });
    };
    CHECK(draw(0) && draw(1) != draw(2));
}

void gpu_picture_apart_fails() {
    // A counter of what is visible where there is no memory: only the drawing finds out.
    Scene s;
    const std::uint32_t front = s.front;
    const auto one = [&](bool good) {
        s.front = good ? front : front | 0x4000;
        s.detail_words[0] = good ? 0 : 0x10;
        s.draw(sheet(-1, -1, 1, 1, 0, 1, 0, 0, 1), {0, 1, 2, 3}, 3);
        s.render();
    };
    CHECK(throws<GpuFault>([&] { one(false); }));
    s.renderer.apart(true);
    one(true);
    s.renderer.frame();
    one(false);
    one(true);
    s.renderer.frame();  // not yet: not even if it is known already
    CHECK(s.at(3, 3) == 0xFF00'00FF);
    CHECK(throws<GpuFault>([&] { s.renderer.frame(); }));
    s.renderer.frame();
    one(false);
    CHECK(throws<GpuFault>([&] { s.renderer.finish(); }));
    one(false);
    s.renderer.reset();
    s.renderer.finish();
}

// A closed page makes others wait, a page that is closed twice is opened twice.
void ram_gate_waits() {
    const auto ram = std::make_shared<Ram>(0x8000, Ram::Kind::Gated), plain = std::make_shared<Ram>(0x8000);
    std::uint8_t* const at = ram->bytes().data();
    CHECK(!ram_gate::inside(plain->bytes().data()));
    if (!ram_gate::inside(at))
        return;  // a host without gates
    at[0x1234] = 5;
    CHECK(ram_gate::inside(at) != at && ram_gate::inside(at + 0x1234)[0] == 5);
    std::uint8_t* const three[] = {at + 0x1000, at + 0x2000, at + 0x4000};
    std::uint8_t* const one[] = {at + 0x1000};
    ram_gate::close(three);
    ram_gate::close(one);
    at[0x3000] = 7;  // between them
    std::thread other([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        ram_gate::open(three);
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        ram_gate::inside(at + 0x1234)[0] = 9;
        ram_gate::open(one);
    });
    at[0x2000] = 1;
    at[0x4FFF] = 1;
    CHECK(at[0x1234] == 9);
    at[0x1234] = 11;
    CHECK(ram_gate::inside(at + 0x1234)[0] == 11 && ram_gate::inside(at + 0x3000)[0] == 7);
    other.join();
}

// Triangles of all sizes and kinds, over and through each other: the same bits however many
// threads draw them, with and without AVX2, and in every version that means to change none.
constexpr std::uint64_t kSameAsEver = 0xA9D8'590D'351A'A10E;
void gpu_picture_same_every_way() {
    const auto drawn = [](unsigned seed, unsigned workers, bool allowed) {
        allow_eights(allowed);
        std::mt19937 random(seed);
        const auto below = [&](unsigned n) { return static_cast<unsigned>(random() % n); };
        const auto between = [&](float least, float most) { return least + (most - least) * static_cast<float>(random() % 10007) / 10006.0f; };
        Scene s(workers);
        const auto usual = s.pixels;
        const std::uint32_t outputs = s.outputs, iterate = s.iterate, depth_stays = 0x10'0000;
        if (seed % 3 == 1)
            s.samples = 0xC000'0000, s.places = 0xEAA6'2E62, s.mean = 0x40'0000;
        if (seed % 3 == 2)
            s.samples = 0x4000'0000, s.places = 0xCC44, s.mean = 0x40'0000;
        Words texels(64 * 32);
        for (std::uint32_t& t : texels)
            t = random();
        const bool more = seed >= 60;  // programs whose pixels look at their neighbours
        for (unsigned n = 0; n < 64 * 32 && more; n++)  // the smaller copies
            texels.push_back(random());
        const std::uint32_t picture = s.put(texels, 4096), counts = s.put(Words(32, 5), 16);
        for (unsigned n = 0; n < 24; n++) {
            // One number at a time: the order of a call's arguments is the compiler's own
            const float size = std::array{0.05f, 0.2f, 1.0f, 3.0f}[below(4)], x = between(-1.1f, 1.1f), y = between(-1.1f, 1.1f);
            const bool leads_away = below(3) == 0;
            Words vertices, indices;
            for (unsigned c = 0; c < 6; c++) {
                const float w = leads_away ? between(0.5f, 2.0f) : 1.0f;
                const float to_x = between(-size, size), to_y = between(-size, size), z = between(-1, 1);
                const float a = between(-0.5f, 1.5f), b = between(-0.5f, 1), c0 = between(0, 1), c1 = between(0, 1);
                const Words one = corner((x + to_x) * w, (y + to_y) * w, z * w, w, a, b, c0, c1);
                vertices.insert(vertices.end(), one.begin(), one.end());
                indices.push_back(c);
            }
            s.pixels = usual;
            s.texture.clear();
            s.outputs = outputs, s.iterate = iterate, s.coordinates = 0, s.iterator = 0;
            s.state_words.clear();
            s.front = (1u + below(7)) << 22;
            s.front |= below(2) ? depth_stays : 0;
            const auto textured = [&](std::uint32_t filter) {
                s.texture = {filter, 3u << 29 | 0x0Cu << 24 | 63u << 12 | 31u, picture, 0x8000'0000u};
                s.iterator = 0xF100, s.iterate = 0x0700'0002, s.outputs = 8u << 24 | 0x1000, s.coordinates = 7;
            };
            switch (below(more ? 11 : 8)) {
            case 0:  // laid over what is there: the usual
                break;
            case 1:  // two of the 16-bit floats taken for one of 32
                s.pixels = {kStart, {0x40A4'0C3D, 0xA01D'8002}};
                break;
            case 2:  // one colour, whatever comes in: 0 or 0xFF turned left by 24
                s.pixels = {kStart, {0x5007'0609, 1u << 30 | 2u << 28 | 1u << 14 | 0x7F}};
                if (below(2))
                    s.iterate = 0;
                break;
            case 3:  // that, and what is there laid over by it
                s.pixels = {kStart, {0x40A0'0A3E, 0xA01D'8000}, {0x8084'8ADD, 0x9000'0000}, {0x8084'8ADD, 0x9000'0000}};
                break;
            case 4:  // some of the pixels go
                s.pixels = {kStart, {0x4888'8505, 0xB003'8000}, {0xF930'0406, 0xF000'0102}, usual[1], usual[2]};
                s.front |= 2u << 25;
                break;
            case 5:
                textured(2u << 6 | 2u << 3);  // the nearest pixel
                s.pixels = {kStart, show(0, 0), kEnd};
                break;
            case 6:
                textured(below(2) ? 1u << 12 | 1u << 10 : 2u << 6 | 2u << 3 | 1u << 12 | 1u << 10);  // the mean of four
                s.pixels = {kStart, show(0, 0), kEnd};
                break;
            case 8:  // from a copy that fits its size on the screen
                textured(2u << 6 | 2u << 3 | 3u << 17 | 31u << 21 | std::array{0u, 1u << 9, 2u << 9, 3u << 9, 1u << 12, 1u << 12 | 1u << 9, 1u << 12 | 2u << 9, 1u << 12 | 3u << 9}[below(8)]);
                s.pixels = {kStart, show(0, 0), kEnd};
                break;
            case 9:  // how a value changes across or down
                s.pixels = {kStart, {0x0800'0000 | 4u << 12 | 1u << 7 | 1u, 2u << 30 | 2u << 28 | (below(2) ? 3u : 4u) << 12}, kEnd};
                break;
            default:  // counted
                s.front |= 0x4000;
                s.state_words = {{1, 7}};
                break;
            }
            s.draw(vertices, indices);
        }
        s.detail_words = {{0, counts}};
        s.render();
        Words out;
        for (std::uint32_t n = 0; n < Scene::kWidth * Scene::kHeight; n++)
            out.push_back(s.memory().word(s.picture + 4 * n));
        out.push_back(s.memory().word(counts + 4 * 7));
        allow_eights(true);
        return out;
    };
    unsigned colours = 0;
    std::uint64_t all = 0;
    for (unsigned seed = 0; seed < 90; seed++) {
        const Words once = drawn(seed, 1, false);
        for (const std::uint32_t word : once)
            all = (all ^ word) * 0x100'0000'01B3;
        for (std::size_t n = 1; n < once.size(); n++)
            colours += once[n] != once[n - 1];
        CHECK(drawn(seed, 1, true) == once && drawn(seed, 16, true) == once && drawn(seed, 16, false) == once);
    }
    CHECK(colours > 90 * 400);  // there is something to be seen
    if (all != kSameAsEver)
        std::printf("the pictures' sum is 0x%016llx\n", static_cast<unsigned long long>(all));
    CHECK(all == kSameAsEver);
}

// All that a picture is made of, to draw it again with one thing changed.
struct Recipe {
    std::uint32_t samples = 0, front = 0x00C0'0000, stencil = 0, depth = bits(1.0f), start = 0x300, filter = 2u << 6 | 2u << 3;
    std::uint32_t format = 0x1'0000, texel = 0xFF20'4060, under = 0x1234'5678;
    std::array<std::uint32_t, 2> clip{0, 0};
    float x = -0.7f, z = 0.25f, w = 1, red = 0.5f;
    bool solid = false, turned = false, other_texture = false, keeps = true, tests = false;
};
Words drawn_from(Scene& s, const Recipe& r, const std::uint32_t (&textures)[2]) {
    const Scene usual;
    s.samples = r.samples ? 0xC000'0000 : 0, s.places = r.samples ? r.samples : 0x88, s.mean = r.samples ? 0x40'0000 : 0;
    s.format = r.format;
    s.clip = r.clip;
    s.detail_words = {{32, r.depth}, {33, r.start}};
    s.background = r.keeps ? s.held(s.picture) : Words{};
    s.renderer.finish();
    for (std::uint32_t n = 0; n < Scene::kWidth * Scene::kHeight; n++)
        s.memory().set_word(s.picture + 4 * n, r.under + (n % 7 << 8));
    s.memory().set_word(textures[0] + 4 * 9, r.texel);
    const auto sheets = [&](bool textured) {
        s.texture.clear();
        s.front = r.front, s.outputs = usual.outputs, s.iterate = usual.iterate, s.coordinates = 0, s.iterator = 0, s.pixels = usual.pixels;
        s.state_words.clear();
        if (r.tests)
            s.front |= 0x100, s.state_words = {{2, r.stencil}};
        if (textured) {
            s.texture = {r.filter, 3u << 29 | 0x0Cu << 24 | 15u << 12 | 15u, textures[r.other_texture], 0x8000'0000u};
            s.iterator = 0xF100, s.iterate = 0x0700'0002, s.outputs = 8u << 24 | 0x1000, s.coordinates = 7;
            s.pixels = {kStart, show(0, 0), kEnd};
        } else if (r.solid) {
            s.pixels = {kStart, {0x40A4'0C3D, 0xA01D'8002}};
        }
        if (textured)
            s.draw(corners({corner(-0.5f, -0.9f, 0, 1, 0, 1, 0, 1), corner(0.9f, -0.9f, 0, 1, 1, 1, 0, 1), corner(-0.5f, 0.5f, 0, 1, 0, 0, 0, 1), corner(0.9f, 0.5f, 0, 1, 1, 0, 0, 1)}),
                   {0, 1, 2, 2, 1, 3});
        else
            s.draw(corners({corner(r.x, -0.8f, r.z, 1, r.red, 0, 1, 0.5f), corner(0.8f * r.w, -0.6f * r.w, 0.3f * r.w, r.w, 0, 1, 0, 1), corner(0, 0.9f, 0.1f, 1, 1, 1, 0, 0.25f)}), {0, 1, 2});
    };
    sheets(r.turned);
    sheets(!r.turned);
    s.render();
    s.renderer.finish();
    Words out;
    for (std::uint32_t n = 0; n < Scene::kWidth * Scene::kHeight; n++)
        out.push_back(s.memory().word(s.picture + 4 * n));
    return out;
}

// The same picture again and again is copied instead of drawn. Whatever changes about it is seen.
void gpu_picture_again() {
    const std::vector<std::function<void(Recipe&)>> changes{
        [](Recipe& r) { r.texel ^= 1; },
        [](Recipe& r) { r.under ^= 0x0100'0000; },
        [](Recipe& r) { r.red = 0.625f; },
        [](Recipe& r) { r.x = -0.65f; },
        [](Recipe& r) { r.z = -0.25f; },
        [](Recipe& r) { r.w = 2; },
        [](Recipe& r) { r.solid = true; },
        [](Recipe& r) { r.turned = true, r.front = 0x01C0'0000; },  // the order alone, where every depth passes
        [](Recipe& r) { r.other_texture = true; },
        [](Recipe& r) { r.filter |= 1u << 12 | 1u << 10; },
        [](Recipe& r) { r.keeps = false; },
        [](Recipe& r) { r.front = 0x0100'0000; },
        [](Recipe& r) { r.turned = true, r.front |= 0x10'0000; },
        [](Recipe& r) { r.depth = bits(0.2f); },
        [](Recipe& r) { r.clip = {2u << 30 | 1u << 16 | 1, 1}; },
        [](Recipe& r) { r.start = 0x200; },
        [](Recipe& r) { r.samples = 0xEAA2'6E26; },
        [](Recipe& r) { r.samples = 0xEAA6'2E62; },
        [](Recipe& r) { r.tests = true, r.stencil = 1u << 25 | 0xFF00; },
        [](Recipe& r) { r.tests = true, r.stencil = 2u << 25 | 0xFF00, r.start = 0x301; },
    };
    const auto places = [](Scene& s, std::uint32_t (&textures)[2]) {
        for (unsigned n = 0; n < 2; n++) {
            Words texels(16 * 16);
            for (std::uint32_t t = 0; t < 256; t++)
                texels[t] = 0xFF00'0000 | t * 0x0001'0305 * (n + 1);
            textures[n] = s.put(texels, 4096);
        }
        s.put(Words(4, 0), 4096);
    };
    for (const bool apart : {false, true})
        for (const std::uint32_t samples : {0u, 0xEAA2'6E26u}) {
            Scene s(apart ? 4 : 1);
            s.renderer.apart(apart);
            std::uint32_t textures[2];
            places(s, textures);
            const std::uint32_t free = s.free, code = s.code;
            const auto fresh = [&](const Recipe& r) {
                Scene other(1);
                std::uint32_t its[2];
                places(other, its);
                return drawn_from(other, r, its);
            };
            Recipe usual;
            usual.samples = samples;
            const Words expected = fresh(usual);
            unsigned seen = 0;
            for (const auto& change : changes) {
                // Other places for the lists and the programs than the last time, now and then
                s.free = free + seen % 3 * 0x400, s.code = code + seen % 5 * 8;
                for (unsigned n = 0; n < 4; n++) {
                    const std::uint64_t before = s.renderer.tiles_copied();
                    CHECK(drawn_from(s, usual, textures) == expected);
                    CHECK(n < 2 || s.renderer.tiles_copied() == before + 6);  // 80 x 48 pixels: all of them
                }
                Recipe changed = usual;
                change(changed);
                const Words other = fresh(changed);
                seen += other != expected;
                for (unsigned n = 0; n < 3; n++)
                    CHECK(drawn_from(s, changed, textures) == other);
            }
            CHECK(seen + (samples ? 1 : 0) == changes.size());  // one of them sets the places that there are
            s.renderer.reset();
            const std::uint64_t before = s.renderer.tiles_copied();
            CHECK(drawn_from(s, usual, textures) == expected && s.renderer.tiles_copied() == before);
        }
}

// What is kept for that does not grow without end: past the limit it is forgotten, and comes again.
void gpu_kept_tiles_limit() {
    Scene s(1);
    std::uint32_t textures[2];
    for (std::uint32_t& t : textures)
        t = s.put(Words(16 * 16, 0xFF20'4060), 4096);
    const Recipe usual;
    Words first;
    for (unsigned n = 0; n < 4; n++)
        first = drawn_from(s, usual, textures);
    const std::size_t all = s.renderer.kept_bytes();
    CHECK(all >= 6 * 2 * 32 * 32 * 4 && all < 1u << 20);  // six tiles, each with its background and its colours
    CHECK(drawn_from(s, usual, textures) == first && s.renderer.kept_bytes() == all);
    s.renderer.keep_at_most(all - 1);
    const std::uint64_t copied = s.renderer.tiles_copied();
    CHECK(drawn_from(s, usual, textures) == first && s.renderer.tiles_copied() == copied && s.renderer.kept_bytes() == 0);
    s.renderer.keep_at_most(all);
    for (unsigned n = 0; n < 2; n++)
        CHECK(drawn_from(s, usual, textures) == first);
    CHECK(s.renderer.kept_bytes() == all && s.renderer.tiles_copied() == copied + 6);
}

// Corners that give their place and nothing else, more than once: such a triangle has no values at all.
void gpu_picture_only_places() {
    Scene s(4);
    s.outputs = 4u << 24;
    s.iterate = 0, s.pixels = {kStart, {0x5007'0609, 1u << 30 | 2u << 28 | 1u << 14 | 0x7F}};  // 0xFF turned left by 24
    s.corners_program = {kStart, {0x3800'0521, 0x8F00'0000}, kEmitVertex};
    s.background = s.held(s.picture);
    const Words under(Scene::kWidth * Scene::kHeight, 0x1122'3344);
    Words first;
    for (unsigned n = 0; n < 4; n++) {
        s.memory().write(s.picture, under.data(), under.size() * 4);
        const std::uint64_t before = s.renderer.tiles_copied();
        s.draw(sheet(-0.5f, -0.5f, 0.5f, 0.5f, 0, 1, 0, 0, 1), {0, 1, 2, 3}, 3);
        s.render();
        s.renderer.finish();
        Words out;
        for (std::uint32_t at = 0; at < Scene::kWidth * Scene::kHeight; at++)
            out.push_back(s.memory().word(s.picture + 4 * at));
        CHECK(std::count(out.begin(), out.end(), 0xFF00'0000u) == Scene::kWidth * Scene::kHeight / 4);
        CHECK(!n || out == first);
        CHECK(n < 2 || s.renderer.tiles_copied() > before);
        first = out;
    }
}

// The background that is what the target held: read from there as from any texture that holds the same.
void gpu_picture_over_itself() {
    const auto drawn = [](bool itself, unsigned kind) {
        Scene s(4);
        std::mt19937 random(kind);
        Words pixels(2 * Scene::kWidth * Scene::kHeight);
        for (std::uint32_t& p : pixels)
            p = random();
        s.picture = s.put(pixels, 4096) + (kind == 1 ? 0x40 : 0);  // lines that cross pages in their middle
        s.memory().write(s.picture, pixels.data(), pixels.size() * 4);
        s.free += 64;
        const std::uint32_t elsewhere = s.put(pixels, 4096);
        s.background = s.held(itself ? s.picture : elsewhere);
        if (kind == 2)  // only a part of it is written
            s.greatest = 60 | 40u << 12;
        if (kind == 3)  // and from a corner on
            s.least = 5 | 3u << 12;
        if (kind == 4)  // blended with itself, so that it does not stay as it was
            s.behind = {kStart, {0x8084'8ADD, 0x9000'0000}};
        if (kind == 8)  // not even looked at
            s.behind = {kStart, {0x5005'0609, 2u << 28 | 1u << 14 | 0x7F}};
        if (kind == 5)
            s.samples = 0xC000'0000, s.places = 0xEAA6'2E62, s.mean = 0x40'0000;
        if (kind == 6)
            s.format = 0x1'0000 | 1u << 20;  // memory has the channels in another order
        if (kind == 7)
            s.stride = 128;  // not how the lines of the texture lie
        s.draw(sheet(-0.5f, -0.5f, 0.3f, 0.7f, 0, 1, 0, 0, 0.5f), {0, 1, 2, 3}, 3);
        s.render();
        Words out;
        for (std::uint32_t n = 0; n < pixels.size(); n++)
            out.push_back(s.memory().word(s.picture + 4 * n));
        CHECK(kind > 1 || (out[0] == pixels[0] && out.back() == pixels.back()));  // where nothing is drawn
        return out;
    };
    for (unsigned kind = 0; kind < 9; kind++)
        CHECK(drawn(true, kind) == drawn(false, kind));
}

void gpu_picture_copies() {
    // The same six indices three times, blended by half: each copy has its own colour, and the last is on top
    Scene s;
    const Words left = sheet(-1, -1, 0, 1, 0, 0, 0, 0, 0);
    s.draw(left, {0, 1, 2, 2, 1, 3});
    s.repeat(left, {bits(1.0f), 0, 0, bits(1.0f), 0, bits(1.0f), 0, bits(1.0f), 0, 0, bits(1.0f), bits(0.5f)}, 6);
    s.render();
    CHECK(s.at(5, 5) == 0xFF80'7F00 && s.at(60, 5) == 0xFF00'0000);
    s.draw(left, {0, 1, 2, 3}, 3);
    s.repeat(left, Words(8, bits(1.0f)), 4);  // copies of a strip, each a strip of its own
    s.render();
    CHECK(s.at(5, 5) == 0xFFFF'FFFF && s.at(35, 40) == 0xFFFF'FFFF && s.at(60, 5) == 0xFF00'0000);
}

void gpu_picture_samples() {
    const auto four = [](Scene& s) { s.samples = 0xC000'0000, s.places = 0xEAA2'6E26, s.mean = 0x40'0000; };  // at x = 6, 14, 2 and 10 sixteenths
    const auto across = [](float pixels) { return pixels / 40.0f - 1.0f; };
    for (const auto [edge, red] : {std::pair{10.25f, 0x3Fu}, {10.5f, 0x7Fu}, {10.75f, 0xBFu}, {11.0f, 0xFFu}}) {  // cut off
        Scene s;
        four(s);
        s.draw(sheet(-1, -1, across(edge), 1, 0, 1, 0, 0, 1), {0, 1, 2, 3}, 3);
        s.render();
        CHECK(s.at(9, 20) == 0xFF00'00FF && s.at(10, 20) == (0xFF00'0000 | red) && s.at(11, 20) == 0xFF00'0000);
    }
    {
        // Each sample has its own depth, and its own colour under what is laid over it
        Scene s;
        four(s);
        s.front = 0x00C0'0000;  // the depth is kept
        s.draw(sheet(-1, -1, across(10.5f), 1, 0, 1, 0, 0, 1), {0, 1, 2, 3}, 3);
        s.draw(sheet(-1, -1, 1, 0, 0.5f, 0, 1, 0, 1), {0, 1, 2, 3}, 3);         // behind it, in the lower half
        s.draw(sheet(-1, -1, 1, 1, -0.5f, 0, 0, 1, 0.5f), {0, 1, 2, 3}, 3);     // before all, by half
        s.render();
        CHECK(s.at(10, 10) == 0xFF80'003F && s.at(9, 10) == 0xFF80'007F && s.at(11, 10) == 0xFF80'0000);
        CHECK(s.at(10, 40) == 0xFF80'3F3F && s.at(9, 40) == 0xFF80'007F && s.at(11, 40) == 0xFF80'7F00);
    }
    {
        // All of them to memory, each a pixel of its own: of a quarter only the one at 2 sixteenths, which lies low
        Scene s;
        four(s);
        s.mean = 0;
        s.picture = s.put(Words(4 * Scene::kWidth * Scene::kHeight, 0x1234'5678), 4096);
        s.stride = 2 * Scene::kWidth, s.greatest = (2 * Scene::kWidth - 1) | (2 * Scene::kHeight - 1) << 12;
        s.draw(sheet(-1, -1, across(10.25f), 1, 0, 1, 0, 0, 1), {0, 1, 2, 3}, 3);
        s.render();
        const auto at = [&](unsigned x, unsigned y) { return s.memory().word(s.picture + 4 * (y * 2 * Scene::kWidth + x)); };
        for (const unsigned y : {0u, 31u, 47u})
            CHECK(at(20, 2 * y) == 0xFF00'0000 && at(20, 2 * y + 1) == 0xFF00'00FF && at(21, 2 * y) == 0xFF00'0000 && at(21, 2 * y + 1) == 0xFF00'0000);
        CHECK(at(19, 5) == 0xFF00'00FF && at(18, 4) == 0xFF00'00FF && at(22, 5) == 0xFF00'0000 && at(159, 95) == 0xFF00'0000);
    }
    const auto stops = [&](std::uint32_t samples, std::uint32_t places, std::uint32_t mean) {
        Scene s;
        s.samples = samples, s.places = places, s.mean = mean;
        return throws<GpuUnknown>([&] { s.render(); });
    };
    CHECK(stops(0x8000'0000, 0xEAA2'6E26, 0x40'0000) && stops(0, 0x88, 0x40'0000) && stops(0, 0x84, 0) && !stops(0, 0x88, 0));
}

// The mean as a dev kit makes it
void gpu_samples_mean() {
    const auto mean = [](Channels channels, bool one, std::array<std::uint32_t, 4> of) { return std::pair{mean_of_samples(channels, one, of), mean_of_samples(channels, one, std::array{of[1], of[3]})}; };
    const std::array bytes{0xF21C'01D7u, 0x4393'0EFAu, 0xA1A9'F324u, 0x0F92'96CEu};
    CHECK(mean(Channels::Bytes, true, bytes) == std::pair(0x797A'66B0u, 0x2992'52E4u) && mean(Channels::SignedBytes, true, bytes) == std::pair(0xF9BA'E6F0u, 0x2992'D2E4u));
    CHECK(mean(Channels::SignedShorts, true, {0x3C28'CD50, 0x2520'A2F1, 0xAF41'003D, 0x00AD'1C18}) == std::pair(0x044D'E325u, 0x12E6'DF84u));
    CHECK(mean(Channels::Shorts, true, {0x3C28'CD5F, 0x2520'A2DF, 0xAF3F'003D, 0x00AD'1C18}) == std::pair(0x444D'6324u, 0x12E6'5F7Bu));
    // 16-bit floats: one by one in two registers, in pairs in one; a small sum keeps the bits of a larger one
    const std::array far{0x133A'BB4Au, 0x0D6A'1D10u, 0x489E'9A07u, 0xC6F4'CC44u}, small{0xB775'94CFu, 0x8690'838Fu, 0x961F'0701u, 0x00DE'1510u};
    CHECK(mean(Channels::Halves, false, far) == std::pair(0x3890'C47Eu, 0xC2F4'C844u) && mean(Channels::Halves, true, far).first == 0x3891'C47E);
    CHECK(mean(Channels::Halves, false, small) == std::pair(0xAF7B'0188u, 0x8348'1110u) && mean(Channels::Halves, false, {0x0479, 0x0221, 0x02F9, 0x03B5}).first == 0x11F);
    // What is not a number always has the same bits then, whatever it came from
    CHECK(mean_of_samples(Channels::Halves, false, std::array{0x0C00'3BFFu, 0xFE00'5FFFu}) == 0x7E00'5C01 && mean_of_samples(Channels::Halves, false, std::array{0x7C00'7FFFu, 0xFC00'0001u}) == 0x7E00'7E00);
    CHECK(mean_of_samples(Channels::Halves, false, std::array{0x7C01'8000u, 0x7BFF'7C00u, 0x3400'0000u, 0u}) == 0x7E00'7C00);
    CHECK(mean_of_samples(Channels::Halves, false, std::array{0x808A'808Au, 0x8239'877Du}) == 0x83BF && mean_of_samples(Channels::Halves, true, std::array{0x808Au, 0x8239u}) == 0x8000);  // of two too small ones the sign is lost
    // The last sum may be larger than any number, one before it is none then
    CHECK(mean(Channels::Halves, true, {0x3024, 0x770C, 0x7A01, 0xEE9B}).first == 0x745A && (mean(Channels::Halves, true, {0x77E4, 0x7864, 0x2B79, 0x08C5}).first & 0x7FFF) > 0x7C00);

    // In a picture: what is left of an edge through the middle of pixel 10
    const auto drawn = [](std::uint32_t format, std::uint32_t low, std::uint32_t high, unsigned bytes) {
        Scene s;
        s.picture = s.put(Words(2 * Scene::kWidth * Scene::kHeight, 0), 4096);
        s.samples = 0xC000'0000, s.places = 0xEAA2'6E26, s.mean = 0x40'0000, s.format = format;
        s.pixels = {kStart};
        for (std::uint32_t n = 0; n < 2; n++)
            s.pixels.push_back({0xFCA0'0001 | ((n ? high : low) >> 21 & 31) << 4 | ((n ? high : low) >> 26) << 12, n << 21 | ((n ? high : low) & 0x1F'FFFF)});
        s.pixels.push_back(kEnd);
        s.draw(sheet(-1, -1, 10.5f / 40.0f - 1.0f, 1, 0, 0, 0, 0, 1), {0, 1, 2, 3}, 3);
        s.render();
        std::uint64_t out = 0;
        s.memory().read(s.picture + (20 * Scene::kWidth + 10) * bytes, &out, bytes);
        return out;
    };
        CHECK((drawn(0x0101'0000, 0x3C00'4000, 0xBC00'0600, 8) & 0xFFFF'FFFF'0000'FFFF) == 0xB800'0200'0000'3C00);  // the background is no float there
    CHECK(drawn(0xE081'0000, 0x80FF'7F01, 0, 4) == 0xBFFF'3F00 && drawn(0x8081'0000, 0xFF, 0, 1) == 0x7F && drawn(0x3081'0000, 0x8000'0003, 0, 4) == 0xBF80'0001);
    CHECK(drawn(0x3001'0000, 0x00FF'FFFF, 0, 2) == 0x7BEF && throws<GpuUnknown>([&] { drawn(0x1081'0000, 0, 0, 4); }));
}

void gpu_picture_interpolates() {
    // Red grows from left to right: evenly on a flat sheet, and not on one that leads away
    for (const float far : {1.0f, 3.0f}) {
        Scene s;
        s.draw(corners({corner(-1, -1, 0, 1, 0, 0, 0, 1), corner(far, -far, 0, far, 1, 0, 0, 1), corner(-1, 1, 0, 1, 0, 0, 0, 1), corner(far, far, 0, far, 1, 0, 0, 1)}), {0, 1, 2, 2, 1, 3});
        s.render();
        for (unsigned x = 0; x < s.kWidth; x += 7) {
            const float across = (static_cast<float>(x) + 0.5f) / s.kWidth, value = across / far / ((1 - across) + across / far);
            const int red = static_cast<int>(s.at(x, 20) & 0xFF);
            CHECK(std::abs(red - static_cast<int>(std::lround(value * 255))) <= 1);
        }
    }
    // A pixel's bits are the value's: it has 15 bits after its first, and what is left over is cut off
    const auto across = [](float from, float to, unsigned x) {
        Scene s;
        s.outputs = 8u << 24 | 0x1000, s.coordinates = 7, s.iterator = 0x0E40'000F, s.iterate = 0x0700'0012, s.pixels = {kStart, show(0, 0), kEnd};
        s.draw(corners({corner(-1, -1, 0, 1, from, 0, 0, 0), corner(1, -1, 0, 1, to, 0, 0, 0), corner(-1, 1, 0, 1, from, 0, 0, 0), corner(1, 1, 0, 1, to, 0, 0, 0)}), {0, 1, 2, 2, 1, 3});
        s.render();
        return s.at(x, 20);
    };
    CHECK(across(65440, 65450, 0) == 0x477F'A000 && across(65440, 65450, 7) == 0x477F'A000 && across(65440, 65450, 8) == 0x477F'A100);
    CHECK(across(-65440, -65450, 7) == 0xC77F'A000 && across(1.0f / 3, 1.0f / 3, 5) == 0x3EAA'AA00);
    // One that is no number has every bit but those, and no sign
    for (const std::uint32_t none : {0x7FC0'0000u, 0xFFC1'2345u})
        CHECK(across(std::bit_cast<float>(none), 1, 20) == 0x7FFF'FF00);
}

// 1 / w of a corner, as a dev kit has it. At all of these the nearest float is the next one.
void gpu_corner_reciprocal() {
    struct Pair {
        std::uint32_t w, over;
    };
    const Pair kit[] = {{0x3F88'0520, 0x3F70'E7DC}, {0x3F98'7000, 0x3F56'F5D1}, {0x3FA6'64C0, 0x3F44'EE42}, {0x3FB7'6700, 0x3F32'AAD3}, {0x3FC7'EE80, 0x3F23'E561}, {0x3FD9'2120, 0x3F16'EA24},
                {0x3FE7'8620, 0x3F0D'8824}, {0x3FF8'2F00, 0x3F04'0802}, {0x3F88'6C65, 0x3F70'3180}, {0x3F98'A105, 0x3F56'B0C7}, {0x3FA7'1045, 0x3F44'2413}, {0x3FB7'E845, 0x3F32'2D3D},
                {0x3FC8'22A5, 0x3F23'BAAD}, {0x3FD8'7E05, 0x3F17'5BD7}, {0x3FE7'7645, 0x3F0D'91D6}, {0x3FF7'9CE5, 0x3F04'55EA}, {0x3F88'08FF, 0x3F70'E101}, {0x3F97'947F, 0x3F58'2D1A},
                {0x3FA6'483F, 0x3F45'1004}, {0x3FB6'C83F, 0x3F33'4601}, {0x3FC6'6ADF, 0x3F25'2591}, {0x3FD8'3CDF, 0x3F17'8971}, {0x3FE7'5F1F, 0x3F0D'A000}, {0x3FF8'9E1F, 0x3F03'CCFF}};
    const auto over = [](std::uint32_t w) { return bits(one_over_w(std::bit_cast<float>(w))); };
    for (const Pair& p : kit) {
        CHECK(over(p.w) == p.over);
        CHECK(over(p.w + (3u << 23)) == p.over - (3u << 23) && over(p.w | 1u << 31) == (p.over | 1u << 31));
    }
    CHECK(over(0x3F80'0000) == 0x3F80'0000 && over(0x4080'0000) == 0x3E80'0000 && over(0x3E80'0000) == 0x4080'0000);
    // All over the way from 1 to 2, in units of the last of 24 bits. The table has 3 to 47 of
    // 160,000 of the kit's a unit off, the nearest float 27,000.
    std::uint64_t sum = 0xCBF2'9CE4'8422'2325;
    std::uint32_t before = 0x3F80'0001;
    for (std::uint32_t part = 0; part < 1u << 23; part += 64) {
        const std::uint32_t at = over(0x3F80'0000 + part);
        CHECK(at < before);
        before = at;
        sum = (sum ^ (part ? at - 0x3E80'0000 : 1u << 24)) * 0x100'0000'01B3;
    }
    CHECK(sum == 0xEE43'48C1'68A3'62FE);
    // What has no such parts is left to the PC
    CHECK(over(0) == 0x7F80'0000 && over(0x7F80'0000) == 0 && std::isnan(one_over_w(std::bit_cast<float>(0x7FC0'0000u))));
}

// To the last bit, as a dev kit has it: values between the corners, and the depth.
void gpu_picture_to_the_bit() {
    struct At {
        int x, y;  // in sixteenths of a pixel
        std::uint32_t value, over = 0x3F80'0000;  // that is 1 / w
    };
    struct Drawn {
        unsigned pixels = 0;
        std::uint64_t sum = 0xCBF2'9CE4'8422'2325;
        void add(std::uint32_t word) { pixels++, sum = (sum ^ word) * 0x100'0000'01B3; }
    };
    const auto place = [](int at) { return static_cast<float>(at) / 16; };
    const auto values = [&](Scene& s, const std::array<At, 3>& all) {
        Words vertices;
        for (const At& at : all)
            for (const std::uint32_t word : {bits(place(at.x)), bits(place(at.y)), bits(0.5f), at.over, at.value, 0u, 0u, 0u})
                vertices.push_back(word);
        s.cull = 0x1'0000, s.outputs = 8u << 24 | 0x1000, s.coordinates = 7, s.iterator = 0x0E40'000F, s.iterate = 0x0700'0012, s.pixels = {kStart, show(0, 0), kEnd};
        s.draw(vertices, {0, 1, 2});
        s.render();
    };
    // Whole triangles, line by line, where w is 1
    struct Whole {
        std::array<At, 3> corners;
        unsigned pixels;
        std::uint64_t sum;
    };
    const Whole even[] = {{{{{837, 88, 0x3D4D'0000}, {223, 705, 0xC081'1800}, {69, 280, 0x3F1F'5000}}}, 684, 0xB063'3B06'E251'9C15},
                {{{{864, 275, 0x4022'3C00}, {925, 654, 0x4062'F800}, {55, 322, 0xBF42'E000}}}, 604, 0x87D5'E320'6E65'1AD5},
                {{{{666, 107, 0x4024'8C00}, {81, 647, 0x40E2'0800}, {702, 371, 0x4096'4800}}}, 341, 0xD1B9'3D8B'1BE0'FE0F}};
    for (const auto& c : even) {
        Scene s;
        values(s, c.corners);
        Drawn all;
        for (unsigned y = 0; y < s.kHeight; y++)
            for (unsigned x = 0; x < s.kWidth; x++)
                if (const std::uint32_t word = s.at(x, y); word != s.at(79, 47))
                    all.add(word);
        CHECK(all.pixels == c.pixels && all.sum == c.sum);
    }
    // Pixels of one that leads away
    Scene s;
    values(s, {{{984, 264, 0x40CD'8800, 0x3F57'D85F}, {355, 271, 0x40D8'EA00, 0x3ED4'BC6E}, {885, 534, 0x40ED'5200, 0x3F42'40B0}}});
    struct Pixel {
        unsigned x, y;
        std::uint32_t value;
    };
    const Pixel away[] = {{23, 17, 0x40DA'0D00}, {44, 17, 0x40D2'5A00}, {31, 18, 0x40D9'0A00}, {51, 18, 0x40D2'C300}, {37, 19, 0x40D9'1300}, {58, 19, 0x40D3'1700}, {47, 20, 0x40D7'C400}, {40, 21, 0x40DC'8C00},
                {33, 22, 0x40E2'B300}, {54, 22, 0x40D9'7600}, {52, 23, 0x40DC'0000}, {53, 24, 0x40DD'8700}, {54, 25, 0x40DF'0400}, {43, 27, 0x40E8'8A00}, {54, 28, 0x40E4'9C00}, {55, 32, 0x40EB'9400}};
    for (const Pixel& c : away)
        CHECK(s.at(c.x, c.y) == c.value);
    // Pixels of one that the viewport places: its first corner is half way between two sixteenths,
    // but 1 / w is rounded first, which leaves it just below
    Scene placed;
    placed.outputs = 8u << 24 | 0x1000, placed.coordinates = 7, placed.iterator = 0x0E40'000F, placed.iterate = 0x0700'0012, placed.pixels = {kStart, show(0, 0), kEnd};
    placed.viewport = {256, 256, 64, 256, 0, 1};
    placed.draw({0xBF29'8E7C, 0xBE13'68DE, 0, 0x3F36'8000, 0x40B4'1200, 0, 0, 0,   //
                 0xC008'49C9, 0xBE96'43A4, 0, 0x400F'5800, 0xC0B2'5800, 0, 0, 0,   //
                 0xBF56'FFD4, 0xBD08'7A2E, 0, 0x3F7B'C000, 0xC081'B600, 0, 0, 0},
                {0, 1, 2});
    placed.render();
    const Pixel through[] = {{19, 17, 0x4095'6700}, {19, 21, 0x406A'B900}, {19, 24, 0x402F'7B00}, {14, 27, 0xBF23'E000}, {24, 28, 0x4020'B100}, {22, 30, 0x3FA8'2C00},
                             {19, 32, 0xBF74'8800}, {18, 34, 0xC049'E200}, {19, 36, 0xC080'F300}, {26, 38, 0xBF40'A700}, {27, 41, 0xBFEB'A800}, {28, 45, 0xC06D'8100}};
    for (const Pixel& c : through)
        CHECK(placed.at(c.x, c.y) == c.value);
    // The depth, again of whole triangles
    const Whole depths[] = {{{{{864, 275, 0x3E3F'AD40}, {925, 654, 0x3F61'1890}, {55, 322, 0x3F11'3E00}}}, 604, 0xEBF7'F20C'7847'62CC},
                  {{{{666, 107, 0x3F05'D960}, {81, 647, 0x3F4D'10A0}, {702, 371, 0x3EDC'95A0}}}, 341, 0x6761'F11F'8641'70B4},
                  {{{{122, 169, 0x3DFC'1400}, {713, 151, 0x3F1B'C590}, {562, 416, 0x3F61'2CB0}}}, 301, 0x6A2B'402A'FB61'165A}};
    for (const auto& c : depths) {
        Scene scene;
        const std::uint32_t depth = scene.put(Words(96 * 64, 0xABAB'ABAB), 4096);
        scene.front = 0x01C0'0000, scene.cull = 0x1'0000;
        scene.detail_words = {{27, 0x10'0000 | 2u << 3 | 2u << 17 | 4}, {29, depth}};
        Words vertices;
        for (const At& at : c.corners)
            for (const std::uint32_t word : {bits(place(at.x)), bits(place(at.y)), at.value, at.over, 0u, 0u, 0u, 0u})
                vertices.push_back(word);
        scene.draw(vertices, {0, 1, 2});
        scene.render();
        Drawn all;
        for (unsigned n = 0; n < 96 * 64; n++)
            if (const std::uint32_t word = scene.memory().word(depth + 4 * n); word != 0xABAB'ABAB && word != bits(1.0f))
                all.add(word);
        CHECK(all.pixels == c.pixels && all.sum == c.sum);
    }
}

void gpu_picture_coordinates() {
    // The same vertices, with their last values as texture coordinates of other kinds
    struct {
        std::uint32_t outputs, coordinates, colour, picture;
    } const cases[] = {{8u << 24 | 0x1000, 7, 0, 0xFF66'3300},       // four values
                       {7u << 24 | 0x1000, 3 << 6, 0, 0xFFFF'8000},  // three, and the fourth is one
                       {8u << 24 | 0x1000, 1 | 1 << 3, 1, 0xFF00'66FF},   // twice two, and the pixels take the second
                       {9u << 24 | 0x1900, 0, 0xA, 0xFF66'3300}};    // a size for points, which these are not
    for (const auto& c : cases) {
        Scene s;
        s.outputs = c.outputs, s.coordinates = c.coordinates, s.colour = c.colour;
        s.draw(sheet(-1, -1, 1, 1, 0, 0, 0.5f, 1, 0.4f), {0, 1, 2, 3}, 3);
        s.render();
        if (s.at(40, 20) != c.picture)
            std::printf("  %x %x: %08x\n", c.outputs, c.coordinates, s.at(40, 20));
        CHECK(s.at(40, 20) == c.picture);
    }
    // Coordinates kept as 16-bit floats: the nearest one is the next byte's
    for (const std::uint32_t halves : {0u, 1u, 2u}) {
        Scene s;
        s.outputs = 8u << 24 | 0x1000, s.coordinates = 7 << 3, s.halves = halves;
        s.iterator = 0x0EC0'000F, s.iterate = 0x0700'0032, s.pixels = {kStart, {0x40A4'0C3D, 0xA01D'8002}};
        s.draw(sheet(-1, -1, 1, 1, 0, 0.58232f, 0.58232f, 0.58232f, 0.58232f), {0, 1, 2, 3}, 3);
        s.render();
        CHECK(s.at(40, 20) == (halves == 2 ? 0x9595'9595 : 0x9494'9494));
    }
    {
        Scene s;
        s.halves = 1u << 10;
        s.draw(sheet(-1, -1, 1, 1, 0, 1, 0, 0, 1), {0, 1, 2, 3}, 3);
        CHECK(throws<GpuUnknown>([&] { s.render(); }));
    }
    Scene s;
    s.outputs = 8u << 24 | 0x1000, s.coordinates = 2, s.colour = 0;
    s.draw(sheet(-1, -1, 1, 1, 0, 1, 0, 0, 1), {0, 1, 2, 3}, 3);
    CHECK(throws<GpuUnknown>([&] { s.render(); }));
}

void gpu_picture_formats() {
    // The same colour as 32-bit floats and as bytes; and where on the screen the pixel is, 40.5 and
    // 20.5, of which the nearest even bytes are made
    const struct {
        std::uint32_t iterator, iterate;
        std::array<std::uint32_t, 2> shade;
        std::uint32_t picture;
    } cases[] = {{0x0ED0'A00F, 0x0700'0032, {0x40A4'0C3D, 0xA01D'8002}, 0x80FF'6633},
                 {0x0EC0'A00F, 0x0700'0002, {0x5004'0001, 0xA000'0000}, 0x80FF'6633},
                 {0x0E40'D00F, 0x0700'0012, {0x40A4'0C3D, 0xA009'0002}, 0x1428'1428}};
    for (const auto& c : cases) {
        Scene s;
        s.iterator = c.iterator, s.iterate = c.iterate, s.pixels = {kStart, c.shade};
        s.draw(sheet(-1, -1, 1, 1, 0, 0.2f, 0.4f, 1, 0.503f), {0, 1, 2, 3}, 3);
        s.render();
        if (s.at(40, 20) != c.picture)
            std::printf("  %x: %08x\n", c.iterator, s.at(40, 20));
        CHECK(s.at(40, 20) == c.picture);
    }
    // A picture of 16-bit floats, eight bytes a pixel: the same colour in the four orders
    const std::uint32_t orders[4][2] = {{0x3400'0000, 0x3800'3C00}, {0x3400'3C00, 0x3800'0000}, {0x3C00'3800, 0x0000'3400}, {0x0000'3800, 0x3C00'3400}};
    for (std::uint32_t n = 0; n < 4; n++) {
        Scene s;
        s.format = 0x0101'0000 | n << 20;
        s.picture = s.put(Words(Scene::kWidth * Scene::kHeight * 2, 0), 4096);
        s.pixels = {kStart, {0x5000'0001, 0xA000'0000}, {0x5004'0001, 0xA020'0081}};
        s.draw(sheet(-1, -1, 1, 1, 0, 0, 0.25f, 1, 0.5f), {0, 1, 2, 3}, 3);
        s.render();
        const std::uint32_t at = s.picture + 8 * (20 * Scene::kWidth + 40);
        if (s.memory().word(at) != orders[n][0] || s.memory().word(at + 4) != orders[n][1])
            std::printf("  %u: %08x %08x\n", n, s.memory().word(at), s.memory().word(at + 4));
        CHECK(s.memory().word(at) == orders[n][0] && s.memory().word(at + 4) == orders[n][1]);
    }
    // Too few registers, a fixed-point value, a depth
    for (const auto& [iterator, iterate] : {std::pair{0x0ED0'A00Fu, 0x0700'0012u}, {0x1EC0'A00Fu, 0x0700'0032u}, {0x0E80'D00Fu, 0x0700'0022u}}) {
        Scene s;
        s.iterator = iterator, s.iterate = iterate;
        s.draw(sheet(-1, -1, 1, 1, 0, 0, 0, 1, 1), {0, 1, 2, 3}, 3);
        CHECK(throws<GpuUnknown>([&] { s.render(); }));
    }
}

void gpu_picture_depth_and_clip() {
    Scene s;
    s.front = 0x0040'0000;  // nearer passes, and is kept
    s.draw(sheet(-1, -1, 1, 1, 0, 1, 0, 0, 1), {0, 1, 2, 3}, 3);
    s.draw(sheet(-1, -1, 1, 1, 0.5f, 0, 1, 0, 1), {0, 1, 2, 3}, 3);   // behind it
    s.draw(sheet(-1, -1, 0, 1, -0.5f, 0, 0, 1, 1), {0, 1, 2, 3}, 3);  // before it, on the left
    s.clip = {0x8000'0000 | 2u << 16 | 2, 1u << 16 | 1};              // only the third tile of the second row
    s.front = 0x01C0'0000 | 0x10'0000;
    s.draw(sheet(-1, -1, 1, 1, 0, 1, 1, 1, 1), {0, 1, 2, 3}, 3);
    s.cull = 1;
    s.clip = {0, 0};
    s.draw(sheet(-1, -1, 1, 1, 0, 1, 1, 1, 1), {0, 1, 2}, 0);  // turns away or not, by the order of its corners
    s.cull = 2;
    s.draw(sheet(-1, -1, 1, 1, 0, 1, 1, 1, 1), {0, 2, 1}, 0);
    s.render();
    CHECK(s.at(10, 47) == s.at(10, 40));
    CHECK(s.at(70, 40) == 0xFFFF'FFFF && s.at(39, 0) == 0xFFFF'0000 && s.at(40, 0) == 0xFF00'00FF && s.at(63, 10) == 0xFF00'00FF);
}

// What is left of a triangle that is cut at the far or the near plane is a fan round one of its
// corners, and the values are those of the fan's triangles. Pixels of a dev kit's, each of which is
// another one with any other fan. Which corners are lost, by the size of y before it is divided:
void gpu_picture_cut() {
    struct Pixel {
        unsigned x, y;
        std::uint32_t value;
    };
    struct Cut {
        std::array<float, 4> viewport;
        std::array<std::array<std::uint32_t, 5>, 3> corners;  // x, y, z, w, value
        std::array<Pixel, 4> pixels;
    };
    const Cut kit[] = {
        // least far
        {{-224, 256, -64, 256}, {{{0x3FBF'7DA0, 0x3F27'0DA0, 0x3FEA'7280, 0x3FC3'8000, 0x3F99'8000},
                   {0x4000'370C, 0x3F83'E848, 0xBF8A'C000, 0x400A'C000, 0xBF00'0000},
                   {0x404C'9498, 0x3F6F'7300, 0x3F29'6800, 0x4050'8000, 0x3E50'0000}}},
         {{{25, 23, 0x3F02'7E00}, {21, 33, 0x3E13'DB00}, {24, 39, 0x3F57'3300}, {18, 45, 0x3DC5'A800}}}},
        // greatest far
        {{-64, 256, -64, 256}, {{{0x3F39'9790, 0x3F1E'1AB0, 0xBFC5'C100, 0x3FCA'8000, 0xBF7A'0000},
                   {0x3EE5'4460, 0x3EAC'0B60, 0xBE96'9600, 0x3F80'8000, 0xBE96'0000},
                   {0x3F91'3838, 0x3F80'6400, 0x40A4'0E00, 0x4064'4000, 0x3FB8'0000}}},
         {{{34, 15, 0x3D53'7A00}, {39, 20, 0xBE4D'8A00}, {49, 23, 0xBEB3'7800}, {48, 28, 0xBF12'FF00}}}},
        // greatest near
        {{-224, 256, -32, 256}, {{{0x3F59'2540, 0x3E09'6100, 0xBEB5'B000, 0x3F64'0000, 0xBECC'0000},
                   {0x4007'05C8, 0x3EAB'B3A0, 0x3F1E'0C00, 0x4014'C000, 0x3E88'0000},
                   {0x407E'3794, 0x3F2E'B660, 0xC0E5'9B60, 0x4087'2000, 0xBFD9'8000}}},
         {{{11, 6, 0xBE48'EA00}, {15, 6, 0xBEAE'3300}, {13, 7, 0xBF10'B800}, {17, 7, 0xBF06'C200}}}},
        // middle far
        {{256, 256, 224, 256}, {{{0xBF5E'B500, 0xBF4C'EC80, 0xBF17'0000, 0x3F80'0000, 0xBF17'0000},
                   {0xBF63'28C0, 0xBF51'8400, 0x3FA0'8000, 0x3F80'0000, 0x3FA0'8000},
                   {0xBF45'4E00, 0xBF57'49C0, 0xBEA0'0000, 0x3F80'0000, 0xBEA0'0000}}},
         {{{46, 11, 0x3E48'9F00}, {38, 13, 0x3EF7'E300}, {42, 14, 0xBE80'9400}, {37, 16, 0xBE95'D900}}}},
        // middle far
        {{0, 256, -160, 256}, {{{0x3F22'C67C, 0x3FEE'5119, 0x4086'8B80, 0x403D'4000, 0x3FB6'0000},
                   {0x3D3A'AFB0, 0x3FA7'4690, 0xBF7C'0400, 0x3FFE'0000, 0xBEFE'0000},
                   {0x3F5D'8695, 0x4019'B1EF, 0x3FF8'1C00, 0x406D'0000, 0x3F06'0000}}},
         {{{56, 3, 0x3F81'CF00}, {28, 5, 0x3E14'FD00}, {56, 5, 0x3F12'5A00}, {14, 7, 0xBE96'7D00}}}},
        // least far, greatest near
        {{192, 256, 64, 256}, {{{0xBF2E'1000, 0xBE3D'C000, 0xBFE4'8000, 0x3F80'0000, 0xBFE4'8000},
                   {0xBF09'9000, 0xBE2D'8000, 0x3FDE'8000, 0x3F80'0000, 0x3FDE'8000},
                   {0xBF32'4000, 0xBE3B'C000, 0x3F32'0000, 0x3F80'0000, 0x3F32'0000}}},
         {{{20, 17, 0x3ED0'3E00}, {22, 17, 0xBDB2'D800}, {31, 18, 0x3F57'8000}, {33, 18, 0x3EB2'0600}}}},
        // middle near, greatest far
        {{-192, 256, 64, 256}, {{{0x3F65'4000, 0xBE15'8000, 0xBFBC'0000, 0x3F80'0000, 0xBFBC'0000},
                   {0x3F46'2000, 0xBCBC'0000, 0xBF6E'0000, 0x3F80'0000, 0xBF6E'0000},
                   {0x3F54'0000, 0xBE4D'C000, 0x3FDB'8000, 0x3F80'0000, 0x3FDB'8000}}},
         {{{26, 27, 0xBEBC'7F00}, {19, 33, 0xBE16'F200}, {20, 37, 0xBF1F'AC00}, {15, 43, 0xBF1F'7E00}}}},
        // least far, middle near, greatest far
        {{32, 256, 192, 256}, {{{0xBD7C'0000, 0xBF31'7000, 0x3F97'0000, 0x3F80'0000, 0x3F97'0000},
                   {0xBD77'0000, 0xBF2A'E000, 0xBF89'8000, 0x3F80'0000, 0xBF89'8000},
                   {0xBDCC'0000, 0xBF24'6000, 0x3FBC'0000, 0x3F80'0000, 0x3FBC'0000}}},
         {{{15, 18, 0x3E7C'A400}, {14, 20, 0x3D8D'3100}, {15, 21, 0xBF36'9900}, {12, 23, 0x3D08'BA00}}}},
        // least near, middle far, greatest near
        {{128, 256, -192, 256}, {{{0xBF48'DD32, 0x4012'1ADE, 0x4051'1980, 0x4031'4000, 0x3F97'0000},
                   {0xBFBA'592E, 0x403F'03FE, 0xC094'E3E0, 0x405E'4000, 0xBFAB'8000},
                   {0xBE92'2D77, 0x3F69'4F34, 0xBF92'A800, 0x3F77'0000, 0xBF98'0000}}},
         {{{46, 24, 0x3DF9'8600}, {42, 28, 0xBED8'0F00}, {48, 32, 0xBF13'8900}, {51, 38, 0xBF54'3600}}}},
        // And with corners of the same y but for its sign
        // least two, unlike signs
        {{32, 30, 32, 30}, {{{0x3F18'E02A, 0xBF1C'7BBD, 0x3F9E'E4D0, 0x3F80'0000, 0xBF82'787A},
                             {0x3F52'3B2B, 0x3F6A'B6A9, 0xBF4A'E9A6, 0x3F80'0000, 0xBF78'2394},
                             {0xBEDF'6DBA, 0x3F1C'7BBD, 0xBEE3'65DD, 0x3F80'0000, 0x3F5D'AD3D}}},
         {{{42, 31, 0xBEFB'0000}, {41, 43, 0xBEAC'C500}, {33, 37, 0x3C90'E200}, {36, 42, 0xBDBC'A400}}}},
        // least two, x decides
        {{32, 30, 32, 30}, {{{0x3FCD'69B9, 0x3F8C'4D23, 0xC0CC'6A26, 0x4032'DF15, 0x3F6F'740A},
                             {0x4028'C7F4, 0xC010'AE6F, 0xBF9B'1F54, 0x4033'8C06, 0xBF8C'6FEC},
                             {0x3EEA'AAE9, 0x3F8C'4D23, 0x3FB5'180B, 0x403C'E3E1, 0x3FE1'9223}}},
         {{{54, 22, 0xBE46'0F00}, {40, 37, 0x3FA4'2000}, {55, 19, 0xBEBC'EB00}, {51, 26, 0x3E12'2200}}}},
        // greatest two, unlike signs
        {{32, 30, 32, 30}, {{{0x3F70'54CC, 0xBF92'6FBA, 0x3F67'0798, 0x3FB9'D7EE, 0x3FE7'6906},
                             {0x4015'B13A, 0x3F92'6FBA, 0xBF86'136A, 0x406D'19BD, 0xBE75'5E99},
                             {0xBFFA'BFD9, 0x3EF1'FE2F, 0xC0F1'B7CE, 0x402B'60CF, 0xBF99'DCE9}}},
         {{{44, 21, 0x3F98'EB00}, {41, 33, 0x3E9E'2700}, {48, 25, 0x3F8E'8600}, {47, 33, 0x3F07'3F00}}}},
        // greatest two, x decides
        {{32, 30, 32, 30}, {{{0xBE7C'C70B, 0x3DC7'9383, 0x40B8'1D46, 0x3FF9'CAD1, 0xBF30'61EB},
                             {0x4037'011D, 0xBF52'7A6A, 0xBF85'3712, 0x4058'130D, 0xBFBE'765B},
                             {0x3ECF'17EA, 0xBF52'7A6A, 0xBFB8'2F99, 0x4014'CB2F, 0x3F16'D200}}},
         {{{37, 24, 0x3DAE'8600}, {38, 26, 0xBE90'3500}, {36, 25, 0xBC87'9300}, {33, 26, 0xBC38'F600}}}},
        // all three
        {{32, 30, 32, 30}, {{{0x3DBC'C2F8, 0xBF24'A138, 0x3F22'C357, 0x3F80'0000, 0x3F74'FF33},
                             {0x3E96'32ED, 0x3F24'A138, 0x3ED4'71DF, 0x3F80'0000, 0x3F90'8EC8},
                             {0xBF2B'F44D, 0x3F24'A138, 0xBFA6'D54E, 0x3F80'0000, 0xBFAB'0D9A}}},
         {{{31, 30, 0x3F05'B700}, {23, 43, 0xBE8C'0900}, {25, 33, 0xBC6E'B200}, {31, 35, 0x3EF4'AF00}}}},
        // both planes
        {{32, 30, 32, 30}, {{{0xBD5E'11D9, 0x3F52'82B7, 0x3FD4'1305, 0x3F80'0000, 0xBF9C'F99B},
                             {0xBEF3'DFB1, 0xBF11'3B58, 0xBFD3'7BA1, 0x3F80'0000, 0x3F7D'E2F4},
                             {0x3E19'6DC4, 0xBF11'3B58, 0xBE9D'A0D4, 0x3F80'0000, 0xBF32'23A4}}},
         {{{33, 21, 0xBF18'4800}, {31, 34, 0xBF40'6B00}, {26, 23, 0xBC9B'5000}, {26, 29, 0xBE32'6A00}}}},
    };
    for (const Cut& c : kit) {
        Scene s;
        s.outputs = 8u << 24 | 0x1000, s.coordinates = 7, s.iterator = 0x0E40'000F, s.iterate = 0x0700'0012, s.pixels = {kStart, show(0, 0), kEnd};
        s.viewport = {c.viewport[0], c.viewport[1], c.viewport[2], c.viewport[3], 0, 1};
        Words vertices;
        for (const auto& corner : c.corners) {
            vertices.insert(vertices.end(), corner.begin(), corner.end());
            vertices.insert(vertices.end(), 3, 0u);
        }
        s.draw(vertices, {0, 1, 2});
        s.render();
        for (const Pixel& p : c.pixels)
            CHECK(s.at(p.x, p.y) == p.value);
    }
}

void gpu_picture_behind_the_eye() {
    // One corner is behind the eye: from the two others the triangle widens downwards without end.
    Scene s;
    s.draw(corners({corner(-1, 0, 0, 1, 1, 0, 0, 1), corner(1, 0, 0, 1, 1, 0, 0, 1), corner(0, -1, 0, -0.5f, 1, 0, 0, 1)}), {0, 1, 2});
    s.render();
    for (unsigned y = 0; y < s.kHeight; y++)
        for (unsigned x = 0; x < s.kWidth; x++)
            CHECK(s.at(x, y) == (y < s.kHeight / 2 ? 0xFF00'0000 : 0xFF00'00FF));
}

// Whatever is read and not known stops, each by itself.
void gpu_picture_unknown_words() {
    using Words1 = std::map<unsigned, std::uint32_t>;
    const auto stops = [](const Words1& state, const Words1& command, const Words1& details, std::uint32_t least = 0, std::uint32_t front = 0x00D0'0000) {
        Scene s;
        s.state_words = state, s.command_words = command, s.detail_words = details, s.least = least, s.front = front;
        s.draw(sheet(-1, -1, 1, 1, 0, 1, 0, 0, 1), {0, 1, 2, 3}, 3);
        return throws<GpuUnknown>([&] { s.render(); });
    };
    CHECK(!stops({}, {}, {}));
    CHECK(!stops({{1, 0xFFF}, {9, 0}, {13, 0}}, {}, {}));  // the index of visibility alone is no bias
    CHECK(stops({{1, 0x0400'0000}}, {}, {}));  // above the depth bias
    CHECK(stops({{9, 1}}, {}, {}) && stops({{13, 1}}, {}, {}));
    CHECK(stops({{7, 0}}, {}, {}));  // one word in place of the two of the region
    CHECK(stops({}, {}, {}, 0, 0x00D0'0400));  // a bit of the front word that nothing sets
    CHECK(stops({{10, 8u << 24 | 0x3800}}, {}, {}) && stops({{12, 4}}, {}, {}) && stops({{12, 0x4000}}, {}, {}) && stops({{14, 0x4000'0000}}, {}, {}));
    for (const auto& [at, value] : {std::pair{7u, 0u}, {147u, 0x1u}, {149u, 0x22u}, {158u, 0u}, {159u, 0u}, {161u, 1u}, {162u, 1u}})
        CHECK(stops({}, {{at, value}}, {}));
    CHECK(!stops({}, {{147, 0x0240'0000}}, {{7, 0x100}}));
    for (const auto& [at, value] : {std::pair{6u, 0u}, {7u, 2u}, {8u, 2u}, {9u, 0u}, {21u, 0u}, {22u, 0u}, {35u, 0u}, {36u, 0u}, {38u, 0u}})
        CHECK(stops({}, {}, {{at, value}}));
}

void gpu_picture_unknown() {
    for (const std::uint32_t front : {0x00C0'8000u, 0x00C0'0400u, 0x08C0'0000u, 0x0CC0'0000u}) {  // as lines, passes 4 and 6
        Scene s;
        s.front = front;
        s.draw(sheet(-1, -1, 1, 1, 0, 1, 0, 0, 1), {0, 1, 2, 3}, 3);
        CHECK(throws<GpuUnknown>([&] { s.render(); }));
    }
    Scene s;
    s.draw(sheet(-1, -1, 1, 1, 0, 1, 0, 0, 1), {0, 1, 2, 3}, 1);  // lines
    CHECK(throws<GpuUnknown>([&] { s.render(); }));
    Scene other;
    Renderer::Command c = other.command();
    c[142] = 2;
    CHECK(throws<GpuUnknown>([&] { other.renderer.geometry(kDirectory, c, other.bases); }));
    c[19] = 9;
    CHECK(throws<GpuUnknown>([&] { other.renderer.scene(kDirectory, c, other.bases); }));
}

// What a pixel program says: pa0.x is the pixel's colour 0, red first.
void gpu_picture_discard_and_depth_replace() {
    // Kill: the pixels are not drawn and their depth stays as it was.
    Scene s;
    s.front = 0x00C0'0000 | 2u << 25;  // nearer or as near; the depth is written
    const auto plain = s.pixels;
    s.pixels = {kStart, {0xF930'0006, 0xF000'0000}};  // kill
    s.draw(sheet(-1, -1, 1, 1, 0.0f, 1, 0, 0, 1), {0, 1, 2, 3}, 3);
    s.render();
    CHECK(s.at(5, 5) == 0xFF00'0000);
    s.pixels = {kStart, {0xF930'0006, 0xF000'0000}};
    s.draw(sheet(-1, -1, 1, 1, -0.5f, 1, 0, 0, 1), {0, 1, 2, 3}, 3);  // all killed: hides nothing
    s.pixels = plain;
    s.front = 0x00C0'0000;
    s.draw(sheet(-1, -1, 1, 1, 0.5f, 0, 0, 1, 1), {0, 1, 2, 3}, 3);
    s.render();
    CHECK(s.at(5, 5) == 0xFFFF'0000);
    // Depth replace: a sheet in the middle says that it is at three quarters, so a later one
    // behind the middle is still before it.
    Scene d;
    const auto usual = d.pixels;
    d.front = 0x00C0'0000 | 5u << 25;
    d.pixels.insert(d.pixels.begin() + 1, {{0xFCA0'F1A0, 0}, {0xFB30'0000, 0xF000'0000}});  // r0 = 0.75, depthf r0
    d.draw(sheet(-1, -1, 1, 1, 0.0f, 1, 0, 0, 1), {0, 1, 2, 3}, 3);
    d.pixels = usual;
    d.front = 0x00C0'0000;
    d.draw(sheet(-1, -1, 1, 1, 0.2f, 0, 0, 1, 1), {0, 1, 2, 3}, 3);
    d.render();
    CHECK(d.at(5, 5) == 0xFFFF'0000);
}

// A scene cut in two by the depth that is stored after the first and loaded before the second
// shows what the whole does.
void gpu_picture_depth_in_memory() {
    struct Case {
        std::uint32_t format, planes, tiled;  // of the control word: its type, what is kept, its layout
        std::uint32_t samples;
    };
    const Case cases[] = {{0, 2, 0, 0}, {0, 2, 1, 0}, {0, 3, 0, 0}, {1, 3, 1, 0}, {2, 2, 0, 0}, {0, 6, 1, 0}, {0, 2, 1, 0xC000'0000}};
    for (const Case& c : cases) {
        Scene s;
        const std::uint32_t depth = s.put(Words(96 * 64 * 4, 0), 4096), stencil = s.put(Words(96 * 64, 0), 4096);
        const std::uint32_t stride = (c.samples ? 160 : 96) / 32 - 1;
        const std::uint32_t kept = 0x10'0000 | stride << 3 | c.tiled << 12 | c.tiled << 16 | c.planes << 13 | c.planes << 17 | c.format << 21 | c.format << 24;
        if (c.samples) {
            s.samples = c.samples;
            s.places = 0xEAA6'2E62;
            s.mean = 0x40'0000;
        }
        s.front = 0x00C0'0000;  // the depth is written
        const Words first = sheet(-1, -1, 0.625f, 1, 0.25f, 1, 0, 0, 1), second = sheet(-0.5f, -1, 1, 1, 0.5f, 0, 0, 1, 1);
        s.draw(first, {0, 1, 2, 3}, 3);
        s.detail_words = {{27, kept | 4}, {28, depth}, {29, depth}, {30, stencil}, {31, stencil}};
        s.render();
        s.draw(second, {0, 1, 2, 3}, 3);
        s.detail_words[27] = kept | 2;
        s.render();
        CHECK(s.at(30, 10) == 0xFF00'0000);  // the red of the first scene is not kept, its depth is
        CHECK(s.at(70, 10) == 0xFFFF'0000);
        CHECK(s.at(30, 40) == 0xFF00'0000 && s.at(65, 40) == 0xFFFF'0000);
    }
}

void gpu_picture_mask_and_visibility() {
    Scene s;
    // Mask: cleared everywhere, set in the left half, then a sheet over all.
    s.state_words = {{2, 0}};
    s.front = 0x00C0'0000 | 0x10'0000 | 3u << 25;
    s.draw(sheet(-1, -1, 1, 1, 0, 0, 0, 0, 1), {0, 1, 2, 3}, 3);
    s.state_words = {{2, 1u << 25}};
    s.draw(sheet(-1, -1, 0, 1, 0, 0, 0, 0, 1), {0, 1, 2, 3}, 3);
    const std::uint32_t counts = s.put(Words(32, 5), 16);
    s.state_words = {{1, 7}};
    s.front = 0x00C0'0000 | 0x10'0000 | 0x4000;  // counted into counter 7
    s.detail_words = {{0, counts}};
    s.draw(sheet(-1, -1, 1, 1, 0, 1, 0, 0, 1), {0, 1, 2, 3}, 3);
    s.render();
    CHECK(s.at(5, 5) == 0xFF00'00FF && s.at(60, 5) == 0xFF00'0000);
    CHECK(s.memory().word(counts + 4 * 7) == 5 + 40 * 48 && s.memory().word(counts) == 5);
}

// Two samples, one lower and further right than the other: an edge between their places either way
void gpu_picture_two_samples() {
    const auto drawn = [](float left, float top, unsigned x, unsigned y) {
        Scene s;
        s.samples = 0x4000'0000, s.places = 0xCC44, s.mean = 0x40'0000;  // at (4, 4) and (12, 12) sixteenths
        s.cull = 0x1'0000;
        s.draw(sheet(left, 48, 80, top, 0, 1, 0, 0, 1), {0, 1, 2, 3}, 3);
        s.render();
        return s.at(x, y) & 0xFF;
    };
    CHECK(drawn(0, 10.5f, 20, 9) == 0 && drawn(0, 10.5f, 20, 10) == 0x7F && drawn(0, 10.5f, 20, 11) == 0xFF);
    CHECK(drawn(20.5f, 0, 19, 10) == 0 && drawn(20.5f, 0, 20, 10) == 0x7F && drawn(20.5f, 0, 21, 10) == 0xFF);
    CHECK(drawn(0, 10.25f, 20, 10) == 0xFF && drawn(0, 10.3125f, 20, 10) == 0x7F && drawn(0, 10.75f, 20, 10) == 0x7F && drawn(0, 10.8125f, 20, 10) == 0);
}

// Depth goes to memory in parts of 32 x 32 samples, those that a shape is in. As a dev kit has it.
void gpu_picture_samples_depth() {
    for (const bool four : {false, true}) {
        Scene s;
        const unsigned stride = four ? 192 : 96;
        const std::uint32_t depth = s.put(Words(std::size_t{stride} * 96, 0xABAB'ABAB), 4096);
        s.samples = four ? 0xC000'0000 : 0x4000'0000, s.places = four ? 0xEAA2'6E26 : 0xCC44, s.mean = 0x40'0000, s.cull = 0x1'0000, s.front = 0x01C0'0000;
        s.detail_words = {{27, 0x10'0000 | (stride / 32 - 1) << 3 | 2u << 17 | 4}, {29, depth}};
        s.draw(corners({corner(2, 2, 0.5f, 1, 1, 0, 0, 1), corner(12, 2, 0.5f, 1, 1, 0, 0, 1), corner(2, 12, 0.5f, 1, 1, 0, 0, 1)}), {0, 1, 2});
        s.render();
        const auto at = [&](unsigned x, unsigned y) { return s.memory().word(depth + 4 * (y * stride + x)); };
        CHECK(at(four ? 7 : 3, 7) == 0x3F00'0000 && at(0, 0) == 0x3F80'0000 && at(31, 31) == 0x3F80'0000);
        CHECK(at(0, 32) == 0xABAB'ABAB && at(32, 0) == 0xABAB'ABAB && at(32, 32) == 0xABAB'ABAB);
    }
}

// Positions that are on the screen already.
void gpu_picture_no_viewport() {
    Scene s;
    s.cull = 0x1'0000;
    s.draw(sheet(10, 8, 30, 20, 0, 0, 1, 0, 1), {0, 1, 2, 3}, 3);
    s.render();
    CHECK(s.at(10, 8) == 0xFF00'FF00 && s.at(29, 19) == 0xFF00'FF00);
    CHECK(s.at(9, 8) == 0xFF00'0000 && s.at(10, 7) == 0xFF00'0000 && s.at(30, 19) == 0xFF00'0000 && s.at(29, 20) == 0xFF00'0000);
    // There w is what the values are to be multiplied by, and the places are not divided by it
    Scene leads;
    leads.cull = 0x1'0000;
    leads.draw(corners({corner(0, 0, 0, 1, 0, 0, 0, 1), corner(80, 0, 0, 0.25f, 1, 0, 0, 1), corner(0, 48, 0, 1, 0, 0, 0, 1), corner(80, 48, 0, 0.25f, 1, 0, 0, 1)}), {0, 1, 2, 3}, 3);
    leads.render();
    for (unsigned x = 0; x < leads.kWidth; x += 7) {
        const float across = (static_cast<float>(x) + 0.5f) / leads.kWidth, value = across * 0.25f / ((1 - across) + across * 0.25f);
        CHECK(std::abs(static_cast<int>(leads.at(x, 20) & 0xFF) - static_cast<int>(std::lround(value * 255))) <= 1);
    }
    Scene far;
    far.cull = 0x1'0000;
    far.draw(sheet(10, 8, 8000, 20, 0, 0, 1, 0, 1), {0, 1, 2, 3}, 3);
    CHECK(throws<GpuUnknown>([&] { far.render(); }));
}

// A pixel program that reads memory; a counter that is set, not added to; and a list that the
// stream goes to and that goes back.
void gpu_picture_memory_set_and_link() {
    Scene s;
    const std::uint32_t colour = s.put({0, 0xFF33'2211});
    const std::uint32_t counts = s.put(Words(32, 5), 16);
    // r0 = the address; pa4 and pa5 = the words there; o0 and o1 = pa4 and pa5
    s.pixels = {kStart,
                {0xFCA0'0000 | (colour >> 21 & 31) << 4 | (colour >> 26) << 12, colour & 0x1F'FFFF},
                op(0x1D, {{53, 1}, {49, 1}, {48, 1}, {39, 1}, {30, kImmediate}, {28, kImmediate}, {21, 4}, {7, 1}}),
                show(0, 4), kEnd};
    s.outputs = 8u << 24 | 0x1800;
    s.state_words = {{1, 7}};
    s.front = 0x00C0'0000 | 0x10'0000 | 0x4000 | 0x4'0000;
    s.detail_words = {{0, counts}};
    s.draw(sheet(-1, -1, 1, 1, 0, 0, 0, 0, 1), {0, 1, 2, 3}, 3);
    // The drawing is in a list of its own, which the stream goes to and which goes back
    const std::uint32_t main = s.put({0, 0xC000'0000});
    Words list = s.stream;
    list.push_back((main + 4) >> 2);
    s.memory().write(main, std::array<std::uint32_t, 1>{s.put(list) >> 2}.data(), 4);
    s.command_words = {{148, main}};
    s.render();
    CHECK(s.at(40, 20) == 0xFF33'2211);
    CHECK(s.memory().word(counts + 4 * 7) == 1 && s.memory().word(counts) == 5);
}

// What is drawn to a surface is what the texture of the same format reads: every format that is
// known, in every order and every layout.
void gpu_picture_surfaces() {
    // A surface's format and its texture's; how many channels of how many bytes
    enum class Kind { Byte, SignedByte, Half, Short, SignedShort, Float };
    constexpr struct {
        std::uint32_t surface, texture;
        unsigned count, bytes;
        Kind kind;
    } formats[] = {{0x0000'0000, 0x0C, 4, 1, Kind::Byte},        {0x1000'0000, 0x98, 3, 1, Kind::Byte},       {0x8080'0000, 0x00, 1, 1, Kind::Byte},
                   {0x9080'0000, 0x01, 1, 1, Kind::SignedByte},  {0xB080'0000, 0x07, 2, 1, Kind::Byte},       {0xC080'0000, 0x08, 2, 1, Kind::SignedByte},
                   {0xE080'0000, 0x0D, 4, 1, Kind::SignedByte},  {0xF000'0000, 0x0B, 1, 2, Kind::Half},       {0x0080'0000, 0x11, 2, 2, Kind::Half},
                   {0x0100'0000, 0x1B, 4, 2, Kind::Half},        {0x2080'0000, 0x0A, 1, 2, Kind::SignedShort}, {0x3080'0000, 0x10, 2, 2, Kind::SignedShort},
                   {0x4080'0000, 0x09, 1, 2, Kind::Short},       {0x5080'0000, 0x0F, 2, 2, Kind::Short},      {0x1080'0000, 0x12, 1, 4, Kind::Float},
                   {0x1100'0000, 0x1E, 2, 4, Kind::Float}};
    // The two registers for a set of four values, and what the texture makes of them
    const auto registers = [](Kind kind, unsigned which, std::array<std::uint32_t, 2>& out, std::array<float, 4>& read) {
        const float halves[2][4] = {{0.25f, 0.5f, 1, 2}, {-1, 4, 0.125f, 8}};
        const int numbers[2][4] = {{0x20, 0x60, 0x50, 0x70}, {0x7F, 0x01, 0x30, 0x11}};
        out = {};
        for (unsigned c = 0; c < 4; c++) {
            const int n = numbers[which][c];
            switch (kind) {
            case Kind::Byte:
                out[0] |= static_cast<std::uint32_t>(n) << (8 * c), read[c] = static_cast<float>(n) / 255;
                break;
            case Kind::SignedByte:
                out[0] |= static_cast<std::uint32_t>(n) << (8 * c), read[c] = static_cast<float>(n) / 127;
                break;
            case Kind::Half:
                out[c / 2] |= to_half(halves[which][c]) << (16 * (c % 2)), read[c] = halves[which][c];
                break;
            case Kind::Short:
            case Kind::SignedShort:
                out[c / 2] |= static_cast<std::uint32_t>(n * 256) << (16 * (c % 2));
                read[c] = static_cast<float>(n * 256) / (kind == Kind::Short ? 65535 : 32767);
                break;
            case Kind::Float:
                if (c < 2)
                    out[c] = bits(halves[which][c]), read[c] = halves[which][c];
                break;
            }
        }
    };
    for (const auto& f : formats)
        for (std::uint32_t swizzle = 0; swizzle < (f.count == 4 ? 4u : f.count == 1 ? 1u : 2u); swizzle++)
            for (const unsigned layout : {0u, 1u, 2u}) {
                Scene s;
                const unsigned width = layout == 2 ? 64 : Scene::kWidth, height = layout == 2 ? 32 : Scene::kHeight;
                s.picture = s.put(Words(128 * 64 * 2, 0), 4096);
                s.format = f.surface | 0x1'0000 | swizzle << 20 | layout << 26;
                s.stride = layout == 1 ? 96 : Scene::kWidth;
                s.greatest = (width - 1) | (height - 1) << 12;
                s.least = layout == 2 ? 2u << 24 | 1u << 28 : 0;
                // All of it one set of values, a small part the other
                std::array<std::uint32_t, 2> out{};
                std::array<float, 4> read[2]{};
                for (unsigned which = 0; which < 2; which++) {
                    registers(f.kind, which, out, read[which]);
                    s.pixels = {kStart};
                    for (std::uint32_t n = 0; n < 2; n++)
                        s.pixels.push_back({0xFCA0'0001 | (out[n] >> 21 & 31) << 4 | (out[n] >> 26) << 12, n << 21 | (out[n] & 0x1F'FFFF)});
                    s.pixels.push_back(kEnd);
                    if (which == 0)
                        s.draw(sheet(-1, -1, 1, 1, 0, 0, 0, 0, 1), {0, 1, 2, 3}, 3);
                    else
                        s.draw(sheet(0, 1 - 12 / 24.0f, 8 / 40.0f, 1 - 10 / 24.0f, 0, 0, 0, 0, 1), {0, 1, 2, 3}, 3);
                }
                s.render();
                const std::uint32_t type = layout == 0 ? 3 : layout == 1 ? 4 : 0;
                const std::uint32_t order = f.count == 1 ? 1 : f.count == 2 ? (swizzle ? 5 : 1) : swizzle;
                const std::uint32_t size = layout == 2 ? 6u << 16 | 5u : (width - 1) << 12 | (height - 1);
                TextureCache cache;
                GpuView view = s.view();
                const Texture& t = cache.get(view, {f.texture & 0x80 ? 0x8000'0000u : 0, type << 29 | (f.texture & 0x1F) << 24 | size, s.picture, 0x8000'0000u | order << 28});
                for (const auto& [x, y, which] : {std::tuple{0u, 0u, 0u}, {39u, 10u, 0u}, {40u, 9u, 0u}, {40u, 10u, 1u}, {47u, 11u, 1u}, {48u, 11u, 0u}, {63u, 31u, 0u}}) {
                    float got[4][64];
                    t.pixel(x, y, 0, got);
                    for (unsigned c = 0; c < 4; c++) {
                        const float wanted = c < f.count ? read[which][c] : f.count == 3 ? 1.0f : 0.0f;
                        if (std::fabs(got[c][0] - wanted) > 1e-4f) {
                            std::printf("  %08x swizzle %u layout %u at %u,%u channel %u: %f, not %f\n", f.surface, swizzle, layout, x, y, c, got[c][0], wanted);
                            CHECK(false);
                        }
                    }
                }
            }
    // The greatest x and y that are written, and the least
    Scene s;
    s.least = 8 | 4 << 12, s.greatest = 30 | 20 << 12;
    s.draw(sheet(-1, -1, 1, 1, 0, 1, 0, 0, 1), {0, 1, 2, 3}, 3);
    s.render();
    CHECK(s.at(8, 4) == 0xFF00'00FF && s.at(30, 20) == 0xFF00'00FF);
    CHECK(s.at(7, 4) == 0x1234'5678 && s.at(8, 3) == 0x1234'5678 && s.at(31, 20) == 0x1234'5678 && s.at(30, 21) == 0x1234'5678);
    // Bits that mean nothing known, formats and orders that there are not
    for (const std::uint32_t format : {0x0001'1000u, 0x0C01'0000u, 0x7001'0000u, 0x3021'0000u}) {
        Scene other;
        other.format = format;
        other.draw(sheet(-1, -1, 1, 1, 0, 1, 0, 0, 1), {0, 1, 2, 3}, 3);
        CHECK(throws<GpuUnknown>([&] { other.render(); }));
    }
}

// Pixels that a surface packs. The numbers are a dev kit's.
void gpu_surface_packs() {
    using Gamma = ColourPacking::Gamma;
    const auto packed = [](std::uint32_t format, std::uint32_t low, std::uint32_t high = 0, unsigned x = 0, unsigned y = 0, Gamma gamma = Gamma::None,
                           bool dither = false) {
        const auto packing = ColourPacking::of(format, gamma, dither);
        CHECK(packing.has_value());
        return packing->pack(low, high, x, y);
    };
    // Bytes lose their lower bits. The swizzle says which channel comes first
    constexpr std::uint32_t kPixel = 0x3BE1'9467, kOther = 0x5A35'D98F;
    CHECK(packed(0x3001'0000, kPixel) == 0xE4AC && packed(0x3011'0000, kPixel) == 0x64BC);
    CHECK(packed(0x4001'0000, kPixel) == 0x724C && packed(0x4011'0000, kPixel) == 0x325C && packed(0x4021'0000, kPixel) == 0x64B8 && packed(0x4031'0000, kPixel) == 0xE498);
    CHECK(packed(0x5001'0000, kPixel) == 0x3E96 && packed(0x5011'0000, kPixel) == 0x369E && packed(0x5021'0000, kPixel) == 0x69E3 && packed(0x5031'0000, kPixel) == 0xE963);
    CHECK(packed(0x6001'0000, kPixel) == 0x3B73 && packed(0xA081'0000, kPixel) == 0xE24C && packed(0xA081'0000, 0x3BFC'54F4) == 0xFD5E);
    // Dithered, by the place: not the alpha of one bit
    const auto dithered = [&](std::uint32_t format, std::uint32_t pixel, unsigned x, unsigned y) { return packed(format, pixel, 0, x, y, Gamma::None, true); };
    CHECK(dithered(0x3001'0000, kPixel, 0, 0) == 0xDCAC && dithered(0x3011'0000, kPixel, 0, 0) == 0x64BB && dithered(0x3001'0000, kOther, 1, 1) == 0x3ED1);
    CHECK(dithered(0x4001'0000, kPixel, 0, 0) == 0x6E4C && dithered(0x4031'0000, 0x3BFC'54F4, 2, 0) == 0xFAFC);
    CHECK(dithered(0x5001'0000, kPixel, 0, 0) == 0x3D96 && dithered(0x5011'0000, 0x237B'F508, 3, 3) == 0x20E8 && dithered(0x5001'0000, 0xC53A'0A4C, 2, 2) == 0xB314);
    // 16-bit floats become whole numbers of 10 bits, or lose their sign and their lower bits, or share an exponent
    constexpr std::uint32_t kLow = 0x2D09'CB76, kHigh = 0xBECA'4171, kLess = 0x1663'002D, kLeast = 0x1D92'0B7E;
    CHECK(packed(0x6281'0000, kLow, kHigh) == 0x3FF1'4000 && packed(0x6291'0000, kLow, kHigh) == 0x0001'43FF);
    CHECK(packed(0x62A1'0000, kLow, kHigh) == 0x0005'0FFC && packed(0x62B1'0000, kLow, kHigh) == 0xFFC5'0000);
    CHECK(packed(0x4301'0000, kLow, kHigh) == 0x20B5'A000 && packed(0x4301'0000, kLess, kLeast) == 0x05B2'CC01 && packed(0x4331'0000, kLess, kLeast) == 0x16CB'3004);
    CHECK(packed(0x2301'0000, kLow, kHigh) == 0x82D6'8000 && packed(0x2311'0000, kLess, kLeast) == 0x0045'985B);
    CHECK(packed(0x3301'0000, kLow, kHigh) == 0x995C'0400 && packed(0x3301'0000, kLess, kLeast) == 0x30EF'3008 && packed(0x3311'0000, kLess, kLeast) == 0x3023'303B);
    CHECK(packed(0x0201'0000, kLow, kHigh) == 0x00FF'1400 && packed(0x3201'0000, kLow, kHigh) == 0xF8A0 && packed(0x5201'0000, kLow, kHigh) == 0x0F10);
    // What is not a number is the largest pattern of a small float but 0 with a shared exponent, which infinity makes the largest
    CHECK(packed(0x2301'0000, 0x7E00'7C01, 0xFE00) == 0x003F'FFFF && packed(0x4301'0000, 0x7C00'FC00, 0x7E00'7FFF) == 0x3FFF'8000 && packed(0x6281'0000, 0x7C00'7E00) == 0x000F'FC00);
    CHECK(packed(0x3301'0000, 0x7E00) == 0x0402'0000 && packed(0x3301'0000, 0x7C00'7BFF) == 0xF803'FEFF && packed(0x3301'0000, 0) == 0x0402'0100);
    // With gamma: sRGB, all but the alpha
    CHECK(packed(0x0201'0000, kLow, kHigh, 0, 0, Gamma::First) == 0x00FF'4F00 && packed(0x0201'0000, kLess, kLeast, 0, 0, Gamma::First) == 0x0101'0500);
    // One and two channels are 16-bit floats then, and the first alone has it
    CHECK(packed(0x8081'0000, 0x3BFC'54F4, 0, 0, 0, Gamma::First) == 0xFF && packed(0x8091'0000, 0xCFD7'3486, 0, 0, 0, Gamma::First) == 0x91);
    CHECK(packed(0xB081'0000, kPixel, 0, 0, 0, Gamma::First) == 0xFC00 && packed(0xB091'0000, kPixel, 0, 0, 0, Gamma::First) == 0x00FC);
    CHECK(!ColourPacking::of(0x0001'0000, Gamma::None, false) && !ColourPacking::of(0x8081'0000, Gamma::None, true));
    CHECK(throws<GpuUnknown>([] { ColourPacking::of(0x0001'0000, Gamma::First, false); }) && throws<GpuUnknown>([] { ColourPacking::of(0x3021'0000, Gamma::None, false); }));
}

// A picture whose pixels are packed, dithered and with gamma: what the program at a tile's end says.
void gpu_picture_packed() {
    const auto drawn = [](std::uint32_t format, std::uint32_t low, std::uint32_t high, std::uint32_t dither, std::uint32_t gamma, unsigned bytes, unsigned x, unsigned y) {
        Scene s;
        s.picture = s.put(Words(Scene::kWidth * Scene::kHeight, 0), 4096);
        s.format = format, s.mean = dither, s.gamma = gamma;
        s.pixels = {kStart};
        for (std::uint32_t n = 0; n < 2; n++)
            s.pixels.push_back({0xFCA0'0001 | ((n ? high : low) >> 21 & 31) << 4 | ((n ? high : low) >> 26) << 12, n << 21 | ((n ? high : low) & 0x1F'FFFF)});
        s.pixels.push_back(kEnd);
        s.draw(sheet(-1, -1, 1, 1, 0, 0, 0, 0, 1), {0, 1, 2, 3}, 3);
        s.render();
        std::uint32_t out = 0;
        s.memory().read(s.picture + (y * Scene::kWidth + x) * bytes, &out, bytes);
        return out;
    };
    CHECK(drawn(0x3001'0000, 0x3BE1'9467, 0, 0, 0, 2, 41, 21) == 0xE4AC && drawn(0x3001'0000, 0x3BE1'9467, 0, 0x0200'0000, 0, 2, 44, 20) == 0xDCAC);
    CHECK(drawn(0x3001'0000, 0x5A35'D98F, 0, 0x0200'0000, 0, 2, 33, 37) == 0x3ED1);
    CHECK(drawn(0x6281'0000, 0x2D09'CB76, 0xBECA'4171, 0, 0, 4, 70, 40) == 0x3FF1'4000);
    CHECK(drawn(0x0201'0000, 0x2D09'CB76, 0xBECA'4171, 0, 0x0040'0000, 4, 70, 40) == 0x00FF'4F00);
    CHECK(throws<GpuUnknown>([&] { drawn(0x0201'0000, 0, 0, 0, 0x0080'0000, 4, 0, 0); }));
    // One channel of bytes is the first or the fourth, one of 16 bits the first or the second; two of bytes may be the first and the fourth
    const auto stored = [&](std::uint32_t format, unsigned bytes) { return drawn(format, 0x3BE1'9467, 0, 0, 0, bytes, 3, 2); };
    CHECK(stored(0x8091'0000, 1) == 0x3B && stored(0x9091'0000, 1) == 0x3B && stored(0xF011'0000, 2) == 0x3BE1 && stored(0x2091'0000, 2) == 0x3BE1 && stored(0x4091'0000, 2) == 0x3BE1);
    CHECK(stored(0xB0A1'0000, 2) == 0x673B && stored(0xB0B1'0000, 2) == 0x3B67 && stored(0xC0A1'0000, 2) == 0x673B && stored(0xC0B1'0000, 2) == 0x3B67);
    CHECK(throws<GpuUnknown>([&] { stored(0x80A1'0000, 1); }) && throws<GpuUnknown>([&] { stored(0x1091'0000, 4); }) && throws<GpuUnknown>([&] { stored(0x00A1'0000, 4); }));
}

// Textures that the program which fetches for the pixels reads: the coordinates as they are,
// divided by the fourth, or as a direction; and what of the texel it gives.
void gpu_picture_texture_fetch() {
    // Draws with the texture in the pixels' first registers, which go to the picture as they are.
    // taken: of the iterator's word. registers: that the texel has. a to d: the coordinates.
    const auto draw = [](std::uint32_t type, std::uint32_t format, unsigned width, unsigned height, const Words& texels, std::uint32_t taken, unsigned registers,
                         std::uint32_t fetch, float a, float b, float c, float d, bool normalize = true) {
        Scene s;
        const std::uint32_t at = s.put(texels, 4096);
        // Clamps, takes the nearest pixel
        s.texture = {2u << 6 | 2u << 3, type << 29 | format << 24 | (width - 1) << 12 | (height - 1), at, normalize ? 0x8000'0000u : 0u};
        s.sampling = fetch;
        s.iterator = 0xF000 | taken << 8;
        s.iterate = 0x0700'0002 | (registers - 1) << 6;
        s.pixels = {kStart, show(0, 0), kEnd};
        s.outputs = 8u << 24 | 0x1000, s.coordinates = 7;
        s.draw(sheet(-1, -1, 1, 1, 0, a, b, c, d), {0, 1, 2, 3}, 3);
        s.render();
        return s.at(40, 20);
    };
    constexpr std::uint32_t kLinearType = 3, kCubeArbitrary = 7, kBytes = 0x0C, kShorts = 0x10, kFloat = 0x12;
    // Red on the left, green on the right
    const Words two{0xFF00'00FF, 0xFF00'FF00};
    CHECK(draw(kLinearType, kBytes, 2, 1, two, 1, 1, 0, 0.2f, 0, 0, 4) == 0xFF00'00FF);
    CHECK(draw(kLinearType, kBytes, 2, 1, two, 1, 1, 0, 1, 0, 0, 4) == 0xFF00'FF00);
    CHECK(draw(kLinearType, kBytes, 2, 1, two, 2, 1, 0, 1, 0, 0, 4) == 0xFF00'00FF);  // divided: a quarter
    CHECK(draw(kLinearType, kBytes, 2, 1, two, 2, 1, 0, 3, 0, 0, 4) == 0xFF00'FF00);
    // A cube map of 8 x 8 (each face 256 bytes apart): the face n is all n + 1
    Words faces(6 * 64);
    for (std::uint32_t n = 0; n < 6 * 64; n++)
        faces[n] = n / 64 + 1;
    for (const auto& [x, y, z, face] : {std::tuple{1.0f, 0.1f, 0.2f, 1u}, {-1.0f, 0.1f, 0.2f, 2u}, {0.1f, 1.0f, 0.2f, 3u}, {0.1f, -1.0f, 0.2f, 4u},
                                        {0.1f, 0.2f, 1.0f, 5u}, {0.1f, 0.2f, -1.0f, 6u}}) {
        Scene s;
        s.texture = {2u << 6 | 2u << 3 | 15u << 17, kCubeArbitrary << 29 | kBytes << 24 | 7u << 12 | 7u, s.put(faces, 4096), 0x8000'0000u};
        s.iterator = 0xF300, s.iterate = 0x0700'0002, s.pixels = {kStart, show(0, 0), kEnd};
        s.outputs = 8u << 24 | 0x1000, s.coordinates = 7;
        s.draw(sheet(-1, -1, 1, 1, 0, x, y, z, 1), {0, 1, 2, 3}, 3);
        s.render();
        CHECK(s.at(40, 20) == face);
    }
    // Two shorts as stored: one register
    CHECK(draw(kLinearType, kShorts, 1, 1, {0x8001'7FFF}, 1, 1, 0, 0, 0, 0, 1) == 0x8001'7FFF);
    // Bytes that are whole numbers, as stored
    CHECK(draw(kLinearType, kBytes, 1, 1, {0x0403'0201}, 1, 1, 0, 0, 0, 0, 1, false) == 0x0403'0201);
    // A float of 32 bits as itself, the only channel: minus zero stays
    CHECK(draw(kLinearType, kFloat, 1, 1, {0x8000'0000}, 1, 1, 3u << 4 | 1u << 6, 0, 0, 0, 1) == 0x8000'0000);
    // One channel as a 16-bit float, and two shorts made into halves (of 1 and -1)
    CHECK((draw(kLinearType, kFloat, 1, 1, {0x3F80'0000}, 1, 1, 2u << 4 | 1u << 6, 0, 0, 0, 1) & 0xFFFF) == 0x3C00);
    CHECK(draw(kLinearType, kShorts, 1, 1, {0x8001'7FFF}, 1, 1, 2u << 4 | 1u << 6, 0, 0, 0, 1) == 0xBC00'3C00);
    // What a target held, for the pixel of the same place: as many values as it has, here two floats
    // of 32 bits, though the program does not say that it wants fewer than four.
    Words held(2 * Scene::kWidth * Scene::kHeight);
    for (std::uint32_t n = 0; n < held.size(); n++)
        held[n] = 0x3F80'0000 + n;
    for (const unsigned value : {0u, 1u}) {
        const auto same = [&](std::uint32_t registers, std::uint32_t fetch) {
            Scene s;
            s.texture = {2u << 6 | 2u << 3, kLinearType << 29 | 0x1Eu << 24 | (Scene::kWidth - 1) << 12 | (Scene::kHeight - 1), s.put(held, 4096), 0x8000'0000u};
            s.sampling = fetch, s.iterator = 0xF800, s.iterate = 0x0700'0002 | (registers - 1) << 6;
            // The first or the second of the two registers
            s.pixels = {kStart, op(0x07, {{40, 5}, {35, value}, {32, 1}, {30, kPrimary}, {24, 1}}), kEnd};
            s.draw(sheet(-1, -1, 1, 1, 0, 0, 0, 0, 1), {0, 1, 2, 3}, 3);
            s.render();
            CHECK(s.at(0, 0) == held[value] && s.at(41, 20) == held[2 * (20 * Scene::kWidth + 41) + value]);
        };
        same(2, 3u << 4);
        same(2, 0);
        CHECK(throws<GpuUnknown>([&] { same(1, 0); }));
        CHECK(throws<GpuUnknown>([&] { same(2, 1u << 4); }));
    }
    // Too few registers, unless there is one channel only; and coordinates that are not there
    CHECK(throws<GpuUnknown>([&] { draw(kLinearType, kBytes, 1, 1, {0}, 1, 1, 3u << 4, 0, 0, 0, 1); }));
    CHECK(draw(kLinearType, kFloat, 1, 1, {0x3F80'1234}, 1, 1, 3u << 4, 0, 0, 0, 1) == 0x3F80'1234);
    CHECK(throws<GpuUnknown>([&] { draw(kLinearType, kBytes, 2, 1, two, 0, 1, 0, 0, 0, 0, 1); }));
}

void gpu_picture_two_sides_and_bias() {
    // Two-sided: the two windings go by their own words, the front's with the clock.
    Scene s;
    s.front = 0x00C0'0000 | 0x10'0000 | 0x800;
    s.state_words = {{3, 0x0000'0000 | 0x10'0000}};  // back faces never pass
    s.draw(sheet(-1, -1, 0, 1, 0, 1, 0, 0, 1), {0, 1, 2}, 0);
    s.draw(sheet(0, -1, 1, 1, 0, 1, 0, 0, 1), {0, 2, 1}, 0);
    s.render();
    CHECK(s.at(5, 40) != 0xFF00'00FF && s.at(5, 5) != 0xFF00'00FF && (s.at(45, 40) == 0xFF00'00FF || s.at(45, 5) == 0xFF00'00FF));
    // Only the back faces have a program.
    Scene o;
    o.front = 0x00C0'0000 | 0x10'0000 | 0x800 | 0x20'0000;
    o.state_words = {{3, 0x00C0'0000 | 0x10'0000}};
    o.draw(sheet(-1, -1, 0, 1, 0, 1, 0, 0, 1), {0, 1, 2}, 0);
    o.draw(sheet(0, -1, 1, 1, 0, 1, 0, 0, 1), {0, 2, 1}, 0);
    o.render();
    CHECK((o.at(5, 40) == 0xFF00'00FF) != (o.at(45, 40) == 0xFF00'00FF));
    // Bias: at the same depth a later sheet that must be nearer passes only with units below zero.
    for (const std::uint32_t bias : {0u, 31u << 16}) {
        Scene b;
        b.front = 0x00C0'0000;
        b.draw(sheet(-1, -1, 1, 1, 0.5f, 1, 0, 0, 1), {0, 1, 2, 3}, 3);
        b.front = 0x0040'0000;  // nearer passes
        b.state_words = {{1, bias}};
        b.draw(sheet(-1, -1, 1, 1, 0.5f, 0, 0, 1, 1), {0, 1, 2, 3}, 3);
        b.render();
        CHECK(b.at(5, 5) == (bias ? 0xFFFF'0000 : 0xFF00'00FF));
    }
}

// A vertex of a line, where on the screen it is
Words dot(float x, float y, float r, float g, float b, float a = 1, float z = 0) {
    return corner((x - Scene::kWidth / 2) / (Scene::kWidth / 2), (Scene::kHeight / 2 - y) / (Scene::kHeight / 2), z, 1, r, g, b, a);
}
// The front word of a line list: polygon mode Line, and a width
std::uint32_t line_front(unsigned width = 1) { return 0x00C0'0000 | 0x10'0000 | 0x8000 | (width - 1) << 28; }

// Draws red lines between pairs of places, and gives which pixels they made
std::vector<bool> lit(std::initializer_list<std::pair<float, float>> ends, unsigned width = 1, std::uint32_t cull = 0, std::uint32_t more = 0, std::uint32_t shape = 1) {
    Scene s;
    s.front = line_front(width) | more, s.cull = cull;
    s.state_words = {{3, 0x10'0000}};  // what faces away never passes
    Words vertices, indices;
    for (const auto& [x, y] : ends) {
        indices.push_back(static_cast<std::uint32_t>(indices.size()));
        const Words one = dot(x, y, 1, 0, 0);
        vertices.insert(vertices.end(), one.begin(), one.end());
    }
    s.draw(vertices, indices, shape);
    s.render();
    std::vector<bool> out;
    for (unsigned y = 0; y < s.kHeight; y++)
        for (unsigned x = 0; x < s.kWidth; x++)
            out.push_back(s.at(x, y) == 0xFF00'00FF);
    return out;
}
// Whether exactly these are lit
bool only(const std::vector<bool>& got, const std::function<bool(int, int)>& wanted) {
    for (int y = 0; y < static_cast<int>(Scene::kHeight); y++)
        for (int x = 0; x < static_cast<int>(Scene::kWidth); x++)
            if (got[static_cast<std::size_t>(y) * Scene::kWidth + static_cast<std::size_t>(x)] != wanted(x, y)) {
                std::printf("  pixel %d, %d\n", x, y);
                return false;
            }
    return true;
}

void gpu_picture_lines() {
    // From the first end's pixel up to the second's, which is left out, whichever way it runs
    CHECK(only(lit({{10.5f, 5.5f}, {60.5f, 5.5f}}), [](int x, int y) { return y == 5 && x >= 10 && x < 60; }));
    CHECK(only(lit({{60.5f, 5.5f}, {10.5f, 5.5f}}), [](int x, int y) { return y == 5 && x > 10 && x <= 60; }));
    CHECK(only(lit({{7.5f, 3.5f}, {7.5f, 40.5f}}), [](int x, int y) { return x == 7 && y >= 3 && y < 40; }));
    CHECK(only(lit({{7.5f, 40.5f}, {7.5f, 3.5f}}), [](int x, int y) { return x == 7 && y > 3 && y <= 40; }));
    CHECK(only(lit({{10.0f, 10.0f}, {40.0f, 40.0f}}), [](int x, int y) { return x == y && x >= 10 && x < 40; }));
    CHECK(only(lit({{40.0f, 10.0f}, {10.0f, 40.0f}}), [](int x, int y) { return x + y == 49 && x >= 10 && x < 40; }));
    // Across its longer way a line has as many pixels as it is wide (of pixels right on a side,
    // those of the lower one where the line falls)
    for (const unsigned width : {2u, 3u, 16u}) {
        const int w = static_cast<int>(width), low = 20 - w / 2;
        CHECK(only(lit({{10.0f, 20.25f}, {60.0f, 20.25f}}, width), [&](int x, int y) { return x >= 10 && x < 60 && y >= low && y < low + w; }));
        CHECK(only(lit({{20.25f, 8.0f}, {20.25f, 44.0f}}, width), [&](int x, int y) { return y >= 8 && y < 44 && x >= low && x < low + w; }));
        CHECK(only(lit({{20.0f, 20.0f}, {40.0f, 40.0f}}, width), [&](int x, int y) { return x >= 20 && x < 40 && y >= x - (w - 1) / 2 && y < x - (w - 1) / 2 + w; }));
    }
    // No side of a line is culled
    for (const std::uint32_t cull : {1u, 2u})
        for (const bool turned : {false, true})
            CHECK(only(lit({{turned ? 30.0f : 10.0f, 5.25f}, {turned ? 10.0f : 30.0f, 5.25f}}, 1, cull), [](int x, int y) { return y == 5 && x >= 10 && x < 30; }));
    // Where a line begins and ends goes by the diamond round the middle of each pixel, whose right
    // corner belongs to it: as a dev kit drew these, without and with the last pixel filled.
    constexpr struct {
        float from, to, at;
        int line, first, last, first_filled, last_filled;
    } measured[] = {{12, 40, 20.5f, 20, 11, 38, 11, 39},          {40, 12, 20.5f, 20, 12, 39, 11, 39},          {12.5f, 40.5f, 20.5f, 20, 12, 39, 12, 40},
                    {40.5f, 12.5f, 20.5f, 20, 13, 40, 12, 40},    {12, 40, 20, 19, 12, 39, 12, 39},             {40, 12, 20, 19, 12, 39, 12, 39},
                    {12, 40, 20.75f, 20, 12, 39, 12, 39},         {12.25f, 40.25f, 20.5f, 20, 12, 39, 12, 40},  {12.75f, 40.75f, 20.5f, 20, 12, 39, 12, 40},
                    {40.25f, 12.25f, 20.5f, 20, 13, 40, 12, 40},  {40.75f, 12.75f, 20.5f, 20, 13, 40, 12, 40},  {12, 40, 20.015625f, 19, 12, 39, 12, 39},
                    {12, 40, 20.46875f, 20, 11, 38, 11, 39},      {20, 20, 20, 0, 1, 0, 1, 0},                  {20.5f, 20.5f, 20.5f, 0, 1, 0, 1, 0},
                    {20.25f, 20.75f, 20.5f, 20, 1, 0, 20, 20},    {20.75f, 20.25f, 20.5f, 20, 1, 0, 20, 20},    {20.5f, 21.5f, 20.5f, 20, 20, 20, 20, 21},
                    {20.875f, 21.125f, 20.5f, 20, 20, 20, 20, 21}};
    for (const auto& m : measured)
        for (const bool fills : {false, true})
            for (const int width : {1, 3}) {
                const auto on = [&](int along, int across) {
                    return std::abs(across - m.line) <= width / 2 && along >= (fills ? m.first_filled : m.first) && along <= (fills ? m.last_filled : m.last);
                };
                const std::uint32_t more = fills ? 0x8'0000 : 0;
                CHECK(only(lit({{m.from, m.at}, {m.to, m.at}}, static_cast<unsigned>(width), 0, more), [&](int x, int y) { return on(x, y); }));
                CHECK(only(lit({{m.at, m.from}, {m.at, m.to}}, static_cast<unsigned>(width), 0, more), [&](int x, int y) { return on(y, x); }));
            }
    // With two sides a line goes by the words of the front
    CHECK(only(lit({{10.5f, 5.5f}, {60.5f, 5.5f}, {60.5f, 9.5f}, {10.5f, 9.5f}}, 1, 0, 0x800),
               [](int x, int y) { return (y == 5 && x >= 10 && x < 60) || (y == 9 && x > 10 && x <= 60); }));
    // Two lines, and an index that is left over
    CHECK(only(lit({{10.5f, 5.5f}, {20.5f, 5.5f}, {30.5f, 9.5f}, {40.5f, 9.5f}, {50.0f, 20.0f}}),
               [](int x, int y) { return (y == 5 && x >= 10 && x < 20) || (y == 9 && x >= 30 && x < 40); }));
    // Cut off at the screen's edges
    CHECK(only(lit({{-100.0f, 5.5f}, {500.0f, 5.5f}}), [](int, int y) { return y == 5; }));
    CHECK(only(lit({{4.5f, 100.0f}, {4.5f, -100.0f}}), [](int x, int) { return x == 4; }));
    CHECK(only(lit({{-100.0f, -50.0f}, {-20.0f, -50.0f}}), [](int, int) { return false; }));
    CHECK(only(lit({{10.0f, 10.0f}, {10.0f, 10.0f}}), [](int, int) { return false; }));
}

void gpu_picture_lines_values() {
    // The depth is the same way between the ends that are moved by half a pixel: as a dev kit has it, but for the last bits
    {
        Scene s;
        const std::uint32_t depth = s.put(Words(std::size_t{96} * 64), 4096);
        s.front = (line_front() & ~0x10'0000u) | 0x8'0000;  // the last pixel filled
        s.detail_words = {{27, 0x10'0000 | 2 << 3 | 2u << 17 | 4}, {29, depth}};
        s.draw(corners({dot(12, 20.5f, 1, 0, 0, 1, -0.5f), dot(40, 20.5f, 1, 0, 0, 1, 0.5f)}), {0, 1}, 1);
        s.render();
        const auto near = [&](unsigned x, std::uint32_t kit) { return std::abs(static_cast<int>(s.memory().word(depth + 4 * (20 * 96 + x)) - kit)) <= 32; };
        CHECK(near(12, 0x3E88'D3DC) && near(13, 0x3E91'A7B9));
    }
    // With several samples in a pixel the ends are cut at each of them: here at 9.5 and 20
    {
        Scene s;
        s.samples = 0x4000'0000, s.places = 0xCC44, s.mean = 0x40'0000;  // at (4, 4) and (12, 12) sixteenths
        s.front = line_front();
        s.draw(corners({dot(10, 10.5f, 1, 0, 0), dot(20.5f, 10.5f, 1, 0, 0)}), {0, 1}, 1);
        s.render();
        for (unsigned x = 7; x < 24; x++)
            CHECK((s.at(x, 10) & 0xFF) == (x == 9 ? 0x7Fu : x > 9 && x < 20 ? 0xFFu : 0u) && (s.at(x, 9) & 0xFF) == 0 && (s.at(x, 11) & 0xFF) == 0);
    }
    // Red grows along the line, evenly where w is the same and not where the line leads away
    for (const float far : {1.0f, 3.0f}) {
        Scene s;
        s.front = line_front(3);
        s.draw(corners({corner(-1, 0, 0, 1, 0, 0, 0, 1), corner(far, 0, 0, far, 1, 0, 0, 1)}), {0, 1}, 1);
        s.render();
        for (unsigned x = 0; x < s.kWidth; x += 7)
            for (unsigned y = 22; y < 25; y++) {
                const float across = (static_cast<float>(x) + 0.5f) / s.kWidth, value = across / far / ((1 - across) + across / far);
                CHECK(std::abs(static_cast<int>(s.at(x, y) & 0xFF) - static_cast<int>(std::lround(value * 255))) <= 1);
            }
    }
    // Behind the eye: what is left runs from the first end downwards without end
    Scene s;
    s.front = line_front();
    s.draw(corners({corner(0, 0, 0, 1, 1, 0, 0, 1), corner(0, -1, 0, -0.5f, 1, 0, 0, 1)}), {0, 1}, 1);
    s.render();
    for (unsigned y = 0; y < s.kHeight; y++)
        for (unsigned x = 0; x < s.kWidth; x++)
            CHECK(s.at(x, y) == (x == 39 && y >= s.kHeight / 2 ? 0xFF00'00FF : 0xFF00'0000));
    // With the first end cut off the line still runs to the second, whose pixel is left out
    Scene back;
    back.front = line_front();
    back.draw(corners({corner(0, -1, 0, -0.5f, 1, 0, 0, 1), dot(40, 20.5f, 1, 0, 0)}), {0, 1}, 1);
    back.render();
    CHECK(back.at(39, 20) == 0xFF00'0000 && back.at(39, 21) == 0xFF00'00FF && back.at(39, 47) == 0xFF00'00FF);
    // Depth hides it, and a wide slanted one is blended once
    s.front = 0x00C0'0000;
    s.draw(sheet(-1, -1, 0, 1, -0.5f, 0, 0, 0, 1), {0, 1, 2, 3}, 3);  // black over the left half
    s.front = line_front(5);
    s.draw(corners({dot(10, 10, 0, 1, 0, 0.5f), dot(70, 40, 0, 1, 0, 0.5f)}), {0, 1}, 1);
    s.render();
    unsigned made = 0;
    for (unsigned y = 0; y < s.kHeight; y++)
        for (unsigned x = 0; x < s.kWidth; x++) {
            const std::uint32_t p = s.at(x, y);
            CHECK(p == 0xFF00'0000 || (x >= 40 && p == 0xFF00'8000));
            made += p != 0xFF00'0000;
        }
    CHECK(made == 30 * 5);
}

// Triangles drawn as their sides, or as their corners
void gpu_picture_outlines() {
    constexpr std::uint32_t kSides = 0x2'8000 ^ 0x8000, kCorners = 0x3'0000 ^ 0x8000;  // in place of lines
    const auto lit_as = [](std::uint32_t mode, unsigned width, std::uint32_t cull = 0, std::uint32_t more = 0, std::uint32_t shape = 0, const Words& order = {0, 1, 2}) {
        const std::uint32_t front = line_front(1) ^ mode;
        Scene s;
        s.front = (front & 0x0FFF'FFFF) | (width - 1) << 28 | more, s.cull = cull;
        s.state_words = {{3, 0x00D0'0000}};  // what faces away is filled
        s.draw(corners({dot(10.5f, 5.5f, 1, 0, 0), dot(40.5f, 5.5f, 1, 0, 0), dot(10.5f, 35.5f, 1, 0, 0), dot(40.5f, 35.5f, 1, 0, 0)}),
               shape ? Words{0, 1, 2, 3} : order, shape);
        s.render();
        std::vector<bool> out;
        for (unsigned y = 0; y < s.kHeight; y++)
            for (unsigned x = 0; x < s.kWidth; x++)
                out.push_back(s.at(x, y) == 0xFF00'00FF);
        return out;
    };
    const auto sides = [](int x, int y) { return (y == 5 && x >= 10 && x <= 40) || (x == 10 && y >= 5 && y <= 35) || (x + y == 45 && x >= 10 && x <= 40); };
    const auto near = [](int x, int y, int to_x, int to_y) { return std::abs(x - to_x) <= 1 && std::abs(y - to_y) <= 1; };
    CHECK(only(lit_as(kSides, 1), sides));
    CHECK(only(lit_as(kCorners, 3), [&](int x, int y) { return near(x, y, 10, 5) || near(x, y, 40, 5) || near(x, y, 10, 35); }));
    CHECK(only(lit_as(kSides, 1, 0, 0, 3), [&](int x, int y) { return sides(x, y) || (y == 35 && x >= 10 && x <= 40) || (x == 40 && y >= 5 && y <= 35); }));
    // They are culled as filled ones are: with 1 those that run with the clock, which are the front
    const auto none = [](int, int) { return false; };
    CHECK(only(lit_as(kSides, 1, 1), none) && only(lit_as(kSides, 1, 2), sides) && only(lit_as(kCorners, 1, 1), none));
    CHECK(only(lit_as(kSides, 1, 1, 0, 0, {0, 2, 1}), sides) && only(lit_as(kSides, 1, 2, 0, 0, {0, 2, 1}), none));
    // Of two sides each has its own way
    const std::vector<bool> both = lit_as(kSides, 1, 0, 0x800, 0, {0, 1, 2, 1, 2, 3});  // the second is a back
    CHECK(!both[20 * Scene::kWidth + 14] && both[25 * Scene::kWidth + 35]);
    // Three corners on one line still have sides; of two places nothing is left
    for (const auto& [last, much] : {std::pair{40.5f, 21u}, {20.5f, 0u}}) {
        Scene s;
        s.front = line_front(1) ^ kSides;
        s.pixels = {kStart, {0xFCA0'0001, 0xFF}, kEnd};
        s.draw(corners({dot(20.5f, 9.5f, 1, 1, 1), dot(30.5f, 9.5f, 1, 1, 1), dot(last, 9.5f, 1, 1, 1)}), {0, 1, 2}, 0);
        s.render();
        unsigned drawn = 0;
        for (unsigned x = 0; x < s.kWidth; x++)
            drawn += s.at(x, 9) == 0xFF;
        CHECK(drawn == much);
    }
    // The values are the triangle's own at each pixel, not those along the side
    Scene s;
    s.front = (line_front(3) ^ kSides);
    s.draw(corners({dot(10.5f, 5.5f, 0, 0, 0), dot(40.5f, 5.5f, 0, 0, 0), dot(10.5f, 35.5f, 1, 0, 0)}), {0, 1, 2}, 0);
    s.render();
    CHECK((s.at(30, 5) & 0xFF) == 0 && std::abs(static_cast<int>(s.at(30, 6) & 0xFF) - 9) <= 1 && std::abs(static_cast<int>(s.at(9, 20) & 0xFF) - 128) <= 1);
}

// Points: squares round their places, as wide as the last value of the vertex says
void gpu_picture_points() {
    const auto lit_points = [](std::initializer_list<std::array<float, 3>> points, bool coordinates) {
        Scene s;
        s.front = line_front(5) ^ 0x8000 ^ 0x1'8000;  // the width of lines says nothing
        s.outputs = 9u << 24 | (coordinates ? 0x1100 : 0x1900), s.coordinates = coordinates ? 7 : 0, s.colour = coordinates ? 0 : 0xA;
        s.corners_program.insert(s.corners_program.begin() + 3, show(8, 6));  // the third of the four is the size as well
        Words vertices, indices;
        for (const auto& [x, y, size] : points) {
            indices.push_back(static_cast<std::uint32_t>(indices.size()));
            const Words one = dot(x, y, 1, 0, size);
            vertices.insert(vertices.end(), one.begin(), one.end());
        }
        s.draw(vertices, indices, 2);
        s.render();
        std::vector<bool> out;
        for (unsigned y = 0; y < s.kHeight; y++)
            for (unsigned x = 0; x < s.kWidth; x++)
                out.push_back(s.at(x, y) != 0xFF00'0000);
        return out;
    };
    for (const bool coordinates : {false, true}) {
        CHECK(only(lit_points({{20.5f, 10.5f, 3}, {60, 30, 2}}, coordinates),
                   [](int x, int y) { return (x >= 19 && x <= 21 && y >= 9 && y <= 11) || (x >= 59 && x <= 60 && y >= 29 && y <= 30); }));
        CHECK(only(lit_points({{30.25f, 20.25f, 4.5f}}, coordinates), [](int x, int y) { return x >= 28 && x <= 31 && y >= 18 && y <= 21; }));
        // None is narrower than a pixel, as a dev kit has it
        CHECK(only(lit_points({{32.64453125f, 32.01953125f, 0}}, coordinates), [](int x, int y) { return x == 32 && y == 31; }));
        for (const float size : {511.0f, 512.0f, 6000.0f, std::numeric_limits<float>::infinity()})  // the widest that there is
            CHECK(only(lit_points({{300.25f, 20.25f, size}}, coordinates), [](int x, int) { return x >= 45; }));
        CHECK(only(lit_points({{32.75390625f, 32.26171875f, 0.25f}, {60.89453125f, 32.71484375f, 0.5f}}, coordinates), [](int x, int y) { return (x == 32 || x == 60) && y == 32; }));
    }
}

// A value, or the place of a texel, that is not that of the pixel's middle where that lies outside of
// a triangle: of the second of four samples, or the third, the fourth, the first, if it is inside. As
// a dev kit has it.
void gpu_picture_centroids() {
    // Coordinates from 0 to 1 over pixel (10, 20); what is right of or below an edge is not drawn
    const auto at = [](bool texel, bool inside, std::uint32_t places, float right, float bottom, float hidden = 0, int slope = 0) {
        Scene s;
        s.samples = places == 0xEAA2'6E26 ? 0xC000'0000 : places == 0xCC44 ? 0x4000'0000 : 0, s.places = places, s.mean = s.samples ? 0x40'0000 : 0;
        s.outputs = 8u << 24 | 0x1000, s.coordinates = 7;
        if (texel) {  // four bits across in one byte, four down in the next
            Words texels(256);
            for (std::uint32_t n = 0; n < 256; n++)
                texels[n] = n % 16 * 16 | n / 16 << 12;
            const std::uint32_t from = s.put(texels, 4096);
            s.texture = {2u << 6 | 2u << 3, 3u << 29 | 0x0Cu << 24 | 15u << 12 | 15u, from, 0x8000'0000u};
            s.iterator = 0xF100 | (inside ? 0x10 : 0), s.iterate = 0x0700'0002, s.pixels = {kStart, show(0, 0), kEnd};
        } else {
            s.iterator = 0x0E40'000F | (inside ? 0x1'0000 : 0), s.iterate = 0x0700'0012, s.pixels = {kStart, {0x40A4'0C3D, 0xA01D'8002}};  // from 0 to 1 as bytes
        }
        if (slope)  // how much further it is in the next pixel, or in the next line
            s.pixels.insert(s.pixels.begin() + 1, {0x08A4'4186, slope == 1 ? 0xA004'3000 : 0xA004'4000});
        const auto lay = [&](float wide, float high, float z) {
            Words corners;
            for (const auto& [x, y] : {std::pair{0.0f, 0.0f}, {wide, 0.0f}, {0.0f, high}, {wide, high}})
                for (const float v : {x / 40 - 1, 1 - y / 24, z, 1.0f, x - 10, y - 20, 0.0f, 1.0f})
                    corners.push_back(bits(v));
            s.draw(corners, {0, 1, 2, 3}, 3);
        };
        if (hidden > 0) {  // something nearer that far across, in black
            const auto shown = s.pixels;
            s.front = 0x00C0'0000, s.pixels = {kStart, {0xFCA0'0001, 0}, kEnd};
            lay(hidden, 40, -0.5f);
            s.pixels = shown;
        }
        lay(right, bottom, 0);
        s.render();
        return s.at(10, 20) & 0xFFFF;
    };
    const auto bytes = [](float u, float v, unsigned drawn, unsigned of) {
        const auto one = [&](float c) { return static_cast<std::uint32_t>(c * 255 + 0.5f) * drawn / of; };
        return one(u) | one(v) << 8;
    };
    constexpr std::uint32_t kOne = 0x88, kFour = 0xEAA2'6E26;
    CHECK(at(false, false, kFour, 30, 30) == bytes(0.5f, 0.5f, 4, 4) && at(false, true, kFour, 30, 30) == bytes(14 / 16.0f, 6 / 16.0f, 4, 4));
    CHECK(at(false, false, kFour, 10.5f, 30) == bytes(0.5f, 0.5f, 2, 4) && at(false, true, kFour, 10.5f, 30) == bytes(2 / 16.0f, 10 / 16.0f, 2, 4));
    CHECK(at(false, true, kFour, 30, 20.25f) == bytes(6 / 16.0f, 2 / 16.0f, 1, 4) && at(false, true, kFour, 10.25f, 30) == bytes(2 / 16.0f, 10 / 16.0f, 1, 4));
    CHECK(at(true, false, kFour, 30, 30) == 0x8080 && at(true, true, kFour, 30, 30) == 0x60E0 && at(true, true, kFour, 10.5f, 30) == 0x5010);
    CHECK(at(false, true, kOne, 30, 30) == bytes(0.5f, 0.5f, 1, 1) && at(true, true, kOne, 30, 30) == 0x8080);
    // A sample that lies behind something else is not one
    CHECK(at(false, true, kFour, 30, 30, 10.5f) == bytes(14 / 16.0f, 6 / 16.0f, 2, 4) && at(false, true, kFour, 30, 30, 11) == 0);
    CHECK(at(false, true, kFour, 10.75f, 30) == bytes(2 / 16.0f, 10 / 16.0f, 3, 4) && at(false, true, kFour, 10.75f, 30, 10.25f) == bytes(10 / 16.0f, 14 / 16.0f, 2, 4));
    // Where the pixel beside it has none, that one's place for the slopes is its first sample's
    CHECK(at(false, true, kFour, 30, 30, 0, 1) == bytes(1, 0, 4, 4) && at(false, true, kFour, 11, 30, 0, 1) == bytes(0.5f, 0, 4, 4));
    CHECK(at(false, true, kFour, 30, 30, 0, 2) == bytes(0, 1, 4, 4) && at(false, true, kFour, 30, 21, 0, 2) == bytes(0, 0.75f, 4, 4));
}

// What tells a program its place in a point, in the three modes that points have. As a dev kit has it.
void gpu_picture_sprites() {
    constexpr std::uint32_t kUp = 0x1'0000, kNone = 0x1'8000, kDown = 0x2'0000;
    const auto ready = [](Scene& s, std::uint32_t mode) {
        s.front = (line_front() & ~0x8000u) | mode, s.outputs = 9u << 24 | 0x1100, s.coordinates = 7;
        s.iterator = 0x4E40'000F, s.iterate = 0x0700'0012, s.pixels = {kStart, {0x40A4'0C3D, 0xA01D'8002}};  // from 0 to 1 as bytes
        s.corners_program.insert(s.corners_program.begin() + 3, show(8, 6));
    };
    const auto bytes = [&](std::uint32_t mode, float x, float y, float size, unsigned at_x, unsigned at_y) {
        Scene s;
        ready(s, mode);
        s.draw(dot(x, y, 1, 0, size), {0}, 2);
        s.render();
        return s.at(at_x, at_y) & 0xFFFF;
    };
    const auto both = [](float u, float v) { return static_cast<std::uint32_t>(u * 255 + 0.5f) | static_cast<std::uint32_t>(v * 255 + 0.5f) << 8; };
    CHECK(bytes(kUp, 32.83984375f, 32.56640625f, 2, 32, 32) == both(0.34375f, 0.53125f) && bytes(kUp, 32.83984375f, 32.56640625f, 2, 33, 33) == both(0.84375f, 0.03125f));
    CHECK(bytes(kDown, 32.83984375f, 32.56640625f, 2, 32, 32) == both(0.34375f, 0.46875f) && bytes(kDown, 32.83984375f, 32.56640625f, 2, 33, 33) == both(0.84375f, 0.96875f));
    CHECK(bytes(kNone, 32.83984375f, 32.56640625f, 2, 32, 32) == 0 && bytes(kNone, 32.83984375f, 32.56640625f, 2, 33, 33) == 0);
    CHECK(bytes(kUp, 32.41015625f, 32.35546875f, 17.82421875f, 40, 40) == both(0.9543762f, 0.04210854f));
    CHECK(bytes(kDown, 32.41015625f, 32.35546875f, 17.82421875f, 40, 40) == both(0.9543762f, 0.95788574f));
    // The place of a texel is the same with another bit: of four in two lines
    const auto texel = [&](std::uint32_t mode, unsigned x, unsigned y) {
        Scene s;
        ready(s, mode);
        const std::uint32_t at = s.put({0xFF00'0001, 0xFF00'0002, 0, 0, 0, 0, 0, 0, 0xFF00'0003, 0xFF00'0004, 0, 0, 0, 0, 0, 0}, 4096);
        s.texture = {2u << 6 | 2u << 3, 3u << 29 | 0x0Cu << 24 | 1u << 12 | 1u, at, 0x8000'0000u};
        s.iterator = 0xF500, s.iterate = 0x0700'0002, s.pixels = {kStart, show(0, 0), kEnd};
        s.draw(dot(20, 20, 1, 0, 8), {0}, 2);
        s.render();
        return s.at(x, y);
    };
    CHECK(texel(kDown, 17, 17) == 0xFF00'0001 && texel(kDown, 22, 17) == 0xFF00'0002 && texel(kDown, 17, 22) == 0xFF00'0003 && texel(kDown, 22, 22) == 0xFF00'0004);
    CHECK(texel(kUp, 17, 17) == 0xFF00'0003 && texel(kUp, 22, 22) == 0xFF00'0002 && texel(kNone, 22, 22) == 0xFF00'0001);
    // At a triangle's corners the place is always 0, and none, as any value, if it has no area
    for (const auto& [last, place] : {std::pair{35.5f, 0u}, {5.5f, 0x7FFF'FF00u}}) {
        Scene s;
        ready(s, 0x3'0000);
        s.pixels = {kStart, show(0, 0), kEnd};
        s.draw(corners({dot(10.5f, 5.5f, 1, 0, 5), dot(40.5f, 5.5f, 1, 0, 5), dot(20.5f, last, 1, 0, 5)}), {0, 1, 2}, 0);
        s.render();
        CHECK(s.at(10, 5) == place && s.at(40, 5) == place && s.at(20, static_cast<unsigned>(last)) == place && s.at(20, 20) != place);
    }
    // What is no point has no such place
    Scene s;
    ready(s, 0);
    s.draw(sheet(-1, -1, 1, 1, 0, 1, 0, 0, 1), {0, 1, 2, 3}, 3);
    CHECK(throws<GpuUnknown>([&] { s.render(); }));
}

// Depth: what is cut off, held and added to it, and what of it memory gets. As a dev kit has it.
void gpu_picture_depth_kept() {
    const auto drawn = [](const Words& vertices, std::uint32_t bias, std::uint32_t format, bool placed = false, std::uint32_t shape = 3) {
        Scene s;
        const std::uint32_t depth = s.put(Words(96 * 64, 0xABAB'ABAB), 4096);
        s.front = 0x01C0'0000 | (shape == 1 ? 0x8000 : 0), s.cull = placed ? 0x1'0000 : 0;
        s.state_words = {{1, bias}};
        s.detail_words = {{27, 0x10'0000 | 2u << 3 | 2u << 17 | format << 24 | 4}, {29, depth}};
        s.draw(vertices, shape == 1 ? Words{0, 1} : Words{0, 1, 2, 3}, shape);
        s.render();
        Words kept(96 * 64);
        s.memory().read(depth, kept.data(), kept.size() * 4);
        return [m = std::move(kept), format](unsigned x, unsigned y) {
            const unsigned at = y * 96 + x;
            return format == 2 ? m[at / 2] >> (16 * (at % 2)) & 0xFFFF : m[at];
        };
    };
    constexpr std::uint32_t kFloat = 0, kPacked = 1, kShort = 2;
    const auto all = [](float z) { return sheet(0, 0, 80, 48, z, 1, 0, 0, 1); };  // on the screen already
    // Units are the least steps of the corner's own depth, whatever the format
    CHECK(drawn(all(0.75f), 15u << 16, kFloat, true)(5, 5) == 0x3F40'000F && drawn(all(0.75f), 16u << 16, kFloat, true)(5, 5) == 0x3F3F'FFF0);
    CHECK(drawn(all(0.25f), 15u << 16, kFloat, true)(5, 5) == 0x3E80'000F && drawn(all(0.25f), 15u << 16, kShort, true)(5, 5) == 0x4000);
    // The factor is for the slopes across and down together
    const Words leaning = corners({corner(0, 0, 0.25f, 1, 1, 0, 0, 1), corner(80, 0, 0.5f, 1, 1, 0, 0, 1), corner(0, 48, 0.375f, 1, 1, 0, 0, 1), corner(80, 48, 0.625f, 1, 1, 0, 0, 1)});
    const auto as_float = [](std::uint32_t v) { return std::bit_cast<float>(v); };
    const float plain = as_float(drawn(leaning, 0, kFloat, true)(20, 20)), moved = as_float(drawn(leaning, 4u << 21, kFloat, true)(20, 20)),
                back = as_float(drawn(leaning, 31u << 21, kFloat, true)(20, 20));
    const float slopes = 0.25f / 80 + 0.125f / 48;
    CHECK(std::abs(moved - plain - 4 * slopes) < 1e-6f && std::abs(plain - back - slopes) < 1e-6f);
    // The same for a line, whose only slope is along the longer way
    const Words line = corners({corner(10, 10, 0.25f, 1, 1, 0, 0, 1), corner(50, 30, 0.5f, 1, 1, 0, 0, 1)});
    const float on_line = as_float(drawn(line, 0, kFloat, true, 1)(30, 20)), moved_line = as_float(drawn(line, 2u << 21, kFloat, true, 1)(30, 20));
    CHECK(std::abs(on_line - (0.25f + 0.25f * 20.5f / 40)) < 1e-6f && std::abs(moved_line - on_line - 2 * 0.25f / 40) < 1e-6f);
    // Memory gets the steps below it: 65536 or 2^24 of them, the last of which is one as well
    CHECK(drawn(all(0.999f), 0, kShort, true)(5, 5) == 0xFFBE && drawn(all(1), 0, kShort, true)(5, 5) == 0xFFFF);
    CHECK((drawn(all(0.9f), 0, kPacked, true)(5, 5) & 0xFF'FFFF) == 0xE6'6666 && (drawn(all(1), 0, kPacked, true)(5, 5) & 0xFF'FFFF) == 0xFF'FFFF);
    // A corner's depth is not below 0, and nothing holds it below 1
    const Words steep = corners({corner(0, 0, -0.5f, 1, 1, 0, 0, 1), corner(80, 0, 1.5f, 1, 1, 0, 0, 1), corner(0, 48, -0.5f, 1, 1, 0, 0, 1), corner(80, 48, 1.5f, 1, 1, 0, 0, 1)});
    const auto far = drawn(steep, 0, kFloat, true);
    CHECK(std::abs(as_float(far(39, 9)) - 1.5f * 39.5f / 80) < 1e-6f && std::abs(as_float(far(79, 9)) - 1.5f * 79.5f / 80) < 1e-6f);
    CHECK(drawn(steep, 0, kShort, true)(79, 9) == 0xFFFF);
    // With the viewport only what lies between -w and w is there, whatever the depths it makes of them
    const auto between = drawn(corners({corner(-1, -1, -2, 1, 1, 0, 0, 1), corner(1, -1, 2, 1, 1, 0, 0, 1), corner(-1, 1, -2, 1, 1, 0, 0, 1), corner(1, 1, 2, 1, 1, 0, 0, 1)}), 0, kFloat);
    CHECK(between(19, 9) == 0x3F80'0000 && between(60, 9) == 0x3F80'0000);
    CHECK(std::abs(as_float(between(20, 9)) - 0.5f / 40) < 1e-6f && std::abs(as_float(between(59, 9)) - 39.5f / 40) < 1e-6f);
    // A tile that no shape touches stays as it was, one whose corner a shape only just touches does not
    const auto part = drawn(corners({corner(2, 2, 0.5f, 1, 1, 0, 0, 1), corner(70, 2, 0.5f, 1, 1, 0, 0, 1), corner(2, 40, 0.5f, 1, 1, 0, 0, 1), corner(2, 40, 0.5f, 1, 1, 0, 0, 1)}), 0, kFloat, true);
    CHECK(part(3, 3) == 0x3F00'0000 && part(0, 0) == 0x3F80'0000 && part(68, 30) == 0x3F80'0000 && part(20, 47) == 0x3F80'0000);
    CHECK(part(33, 33) == 0xABAB'ABAB && part(79, 47) == 0xABAB'ABAB);
}

// What of a line is not known stops
void gpu_picture_lines_unknown() {
    const auto stops = [](std::uint32_t front, std::uint32_t shape = 1, std::uint32_t bias = 0, std::uint32_t back = 0) {
        Scene s;
        s.front = front, s.state_words = {{1, bias}, {3, back}};
        s.draw(sheet(-1, -1, 1, 1, 0, 1, 0, 0, 1), {0, 1, 2, 3}, shape);
        return throws<GpuUnknown>([&] { s.render(); });
    };
    CHECK(!stops(line_front()) && !stops(line_front(16), 1, 0xFFF));
    for (const std::uint32_t mode : {0u, 0x1'0000u, 0x1'8000u, 0x2'0000u, 0x2'8000u, 0x3'0000u, 0x3'8000u})
        CHECK(stops((line_front() & ~0x3'8000u) | mode));
    for (const std::uint32_t shape : {0u, 3u, 4u})
        for (const std::uint32_t mode : {0x8000u, 0x1'0000u, 0x1'8000u, 0x2'0000u, 0x3'8000u})
            CHECK(stops((line_front() & ~0x3'8000u) | mode, shape));  // triangles as what they are not
    CHECK(stops(line_front(), 2) && stops(line_front() ^ 0x8000 ^ 0x1'8000, 2));  // points as lines, and without a size
    CHECK(stops(line_front(), 5));
}

}  // namespace

void register_gpu_draw_tests(std::map<std::string, std::function<void()>>& tests) {
    tests["gpu_picture"] = gpu_picture;
    tests["gpu_picture_same_every_way"] = gpu_picture_same_every_way;
    tests["gpu_picture_again"] = gpu_picture_again;
    tests["gpu_kept_tiles_limit"] = gpu_kept_tiles_limit;
    tests["gpu_picture_over_itself"] = gpu_picture_over_itself;
    tests["gpu_picture_only_places"] = gpu_picture_only_places;
    tests["gpu_picture_copies"] = gpu_picture_copies;
    tests["gpu_picture_apart"] = gpu_picture_apart;
    tests["gpu_picture_apart_textures"] = gpu_picture_apart_textures;
    tests["gpu_picture_apart_small"] = gpu_picture_apart_small;
    tests["gpu_picture_many_vertices"] = gpu_picture_many_vertices;
    tests["gpu_picture_vertex_texture"] = gpu_picture_vertex_texture;
    tests["gpu_picture_vertex_registers"] = gpu_picture_vertex_registers;
    tests["gpu_picture_one_colour"] = gpu_picture_one_colour;
    tests["gpu_picture_unseen_texture"] = gpu_picture_unseen_texture;
    tests["gpu_picture_apart_fails"] = gpu_picture_apart_fails;
    tests["ram_gate_waits"] = ram_gate_waits;
    tests["gpu_picture_samples"] = gpu_picture_samples;
    tests["gpu_samples_mean"] = gpu_samples_mean;
    tests["gpu_picture_interpolates"] = gpu_picture_interpolates;
    tests["gpu_corner_reciprocal"] = gpu_corner_reciprocal;
    tests["gpu_picture_to_the_bit"] = gpu_picture_to_the_bit;
    tests["gpu_picture_coordinates"] = gpu_picture_coordinates;
    tests["gpu_picture_formats"] = gpu_picture_formats;
    tests["gpu_picture_depth_and_clip"] = gpu_picture_depth_and_clip;
    tests["gpu_picture_cut"] = gpu_picture_cut;
    tests["gpu_picture_behind_the_eye"] = gpu_picture_behind_the_eye;
    tests["gpu_picture_unknown"] = gpu_picture_unknown;
    tests["gpu_picture_unknown_words"] = gpu_picture_unknown_words;
    tests["gpu_picture_discard_and_depth_replace"] = gpu_picture_discard_and_depth_replace;
    tests["gpu_picture_depth_in_memory"] = gpu_picture_depth_in_memory;
    tests["gpu_picture_mask_and_visibility"] = gpu_picture_mask_and_visibility;
    tests["gpu_picture_texture_fetch"] = gpu_picture_texture_fetch;
    tests["gpu_picture_surfaces"] = gpu_picture_surfaces;
    tests["gpu_surface_packs"] = gpu_surface_packs;
    tests["gpu_picture_packed"] = gpu_picture_packed;
    tests["gpu_picture_two_samples"] = gpu_picture_two_samples;
    tests["gpu_picture_samples_depth"] = gpu_picture_samples_depth;
    tests["gpu_picture_no_viewport"] = gpu_picture_no_viewport;
    tests["gpu_picture_memory_set_and_link"] = gpu_picture_memory_set_and_link;
    tests["gpu_picture_two_sides_and_bias"] = gpu_picture_two_sides_and_bias;
    tests["gpu_picture_outlines"] = gpu_picture_outlines;
    tests["gpu_picture_points"] = gpu_picture_points;
    tests["gpu_picture_centroids"] = gpu_picture_centroids;
    tests["gpu_picture_sprites"] = gpu_picture_sprites;
    tests["gpu_picture_depth_kept"] = gpu_picture_depth_kept;
    tests["gpu_picture_lines"] = gpu_picture_lines;
    tests["gpu_picture_lines_values"] = gpu_picture_lines_values;
    tests["gpu_picture_lines_unknown"] = gpu_picture_lines_unknown;
}
