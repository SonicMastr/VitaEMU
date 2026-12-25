// What the tests of the GPU share: memory as the GPU sees it, and a scene that draws into it.
#pragma once

#include <array>
#include <bit>
#include <cstdint>
#include <initializer_list>
#include <map>
#include <memory>
#include <utility>
#include <vector>

#include "hw/gpu/gpu_memory.h"
#include "hw/gpu/renderer.h"

namespace gpu_test {

using namespace vitaemu;

using Words = std::vector<std::uint32_t>;

inline constexpr Addr kDram = 0x4000'0000;
inline constexpr std::uint32_t kGpu = 0x6000'0000;     // where the GPU sees the memory from kData on
inline constexpr Addr kData = kDram + 0x10'0000, kDirectory = kDram, kTable = kDram + 0x1000;
inline constexpr std::uint32_t kCode = kGpu + 0x1'0000;  // every code base

inline std::uint32_t bits(float v) { return std::bit_cast<std::uint32_t>(v); }

// An instruction of a group: its other fields, each as where it starts and its value.
inline std::array<std::uint32_t, 2> op(unsigned group, std::initializer_list<std::pair<unsigned, std::uint64_t>> fields) {
    std::uint64_t word = std::uint64_t{group} << 59;
    for (const auto& [at, value] : fields)
        word |= value << at;
    return {static_cast<std::uint32_t>(word >> 32), static_cast<std::uint32_t>(word)};
}
constexpr unsigned kPrimary = 2, kSecondary = 3, kImmediate = 2;  // as the second and third source
// Two registers from pa(from) to o(to), both even
inline std::array<std::uint32_t, 2> show(unsigned to, unsigned from) { return op(0x07, {{40, 5}, {35, 4}, {32, 1}, {30, kPrimary}, {24, 3}, {18, to / 2}, {6, from / 2}}); }

struct World {
    Bus bus;
    std::shared_ptr<Ram> ram = std::make_shared<Ram>(0x50'0000, Ram::Kind::Gated);
    CodeBases bases{};
    std::uint32_t free = kGpu + 0x2'0000, code = kCode;

    World() {
        bus.map_ram(kDram, ram, 0, 0x50'0000, "dram");
        bus.write(kDirectory + 4 * (kGpu >> 22), 4, kTable | 1);  // pages of 4 KiB
        for (Addr n = 0; n < 1024; n++)
            bus.write(kTable + 4 * n, 4, (kData + n * 0x1000) | 1);
        bases.fill(kCode);
    }
    GpuView view() { return GpuView(bus, kDirectory); }
    GpuMemory memory() { return GpuMemory(bus, kDirectory); }
    std::uint32_t put(const Words& words, std::uint32_t align = 16) {
        free = (free + align - 1) & ~(align - 1);
        const std::uint32_t at = free;
        memory().write(at, words.data(), words.size() * 4);
        free += static_cast<std::uint32_t>(words.size()) * 4;
        return at;
    }
    // Instructions, each as {high, low}; gives the name that a PDS program calls them by.
    std::uint32_t shader(const std::vector<std::array<std::uint32_t, 2>>& instructions) {
        const std::uint32_t name = (code - kCode) << 1;
        for (const auto& [high, low] : instructions) {
            const std::uint32_t words[2] = {low, high};
            memory().write(code, words, 8);
            code += 8;
        }
        return name;
    }
    // Data (in groups of four words) and code of a PDS program: its address, and its data's size.
    struct Small {
        std::uint32_t at, size;
    };
    Small small(Words data, const Words& program) {
        data.resize((data.size() + 3) / 4 * 4);
        const std::uint32_t size = static_cast<std::uint32_t>(data.size() / 4);
        data.insert(data.end(), program.begin(), program.end());
        data.push_back(0xAF00'0000);
        return {put(data), size};
    }
};

inline constexpr std::array<std::uint32_t, 2> kStart{0xFA44'0700, 0}, kEmitVertex{0xFB27'5000, 0xA020'0000}, kEnd{0xF804'0140, 0};

// A scene: a black background, and triangles of three vertices {x, y, z, w, r, g, b, a}.
struct Scene : World {
    static constexpr unsigned kWidth = 80, kHeight = 48;
    Renderer renderer;
    std::uint32_t picture = put(Words(kWidth * kHeight, 0x1234'5678), 4096);
    std::uint32_t front = 0x00C0'0000 | 0x10'0000;  // nearer or as near passes; the depth stays
    std::uint32_t cull = 0, format = 0x1'0000;
    std::uint32_t samples = 0, places = 0x88, mean = 0;  // one in the middle of each pixel
    std::uint32_t gamma = 0;  // these two are of the last instruction at the end of a tile
    std::array<std::uint32_t, 2> clip{0, 0};
    std::array<float, 6> viewport{kWidth / 2.0f, kWidth / 2.0f, kHeight / 2.0f, kHeight / -2.0f, 0.5f, 0.5f};
    // Words of the state, the command and its details that are not as the library sends them
    std::map<unsigned, std::uint32_t> state_words, command_words, detail_words;
    std::uint32_t least = 0;  // of the picture's corner
    // The surface's pixels from a line to the next, and its greatest x and y
    std::uint32_t stride = kWidth, greatest = (kWidth - 1) | (kHeight - 1) << 12;
    // What a vertex has, and which of it is the pixels' colour: at first four values as colour 0
    std::uint32_t outputs = 8u << 24 | 0x1800, coordinates = 0, halves = 0, colour = 0xA;
    // What a pixel is given instead, how (0: it is given nothing), and its program
    std::uint32_t iterator = 0, iterate = 0x0700'0052;
    std::vector<std::array<std::uint32_t, 2>> pixels{kStart, {0x40A0'0A3E, 0xA01D'8000}, {0x8084'8ADD, 0x9000'0000}};
    // A texture that is fetched for the pixels, and how: bits of the instruction that does it
    Words texture;
    std::uint32_t sampling = 0;
    // A texture that the background is, pixel by pixel, and the program that is given it
    Words background;
    std::vector<std::array<std::uint32_t, 2>> behind{kStart, op(0x07, {{40, 5}, {35, 4}, {32, 1}, {30, kPrimary}, {24, 1}}), kEnd};  // o0 = pa0
    // The vertices' program: their eight registers as they are
    std::vector<std::array<std::uint32_t, 2>> corners_program{kStart, {0x3800'0521, 0x8F00'0000}, {0x3800'0521, 0x8F08'0080}, kEmitVertex};
    Words stream;

    explicit Scene(unsigned workers = 0) : renderer(bus, workers) {}

    void draw(const Words& vertices, const Words& indices, std::uint32_t shape = 0) {
        // For the pixels: colour 0 as four 16-bit floats, made into bytes, laid over what is there
        const auto nothing = small({}, {});
        const std::uint32_t shade = shader(pixels);
        const std::uint32_t taken = iterator ? iterator : 0x2EC0'000F | colour << 12;
        const auto pixel = !iterate          ? small({taken, 0, 0, 0, shade, 0, 0, 0}, {0x0704'0185})
                           : texture.empty() ? small({taken, 0, 0, 0, shade, 0, 0, 0}, {iterate, 0x0704'0185})
                                           : small({taken, 0, 0, 0, texture[0], texture[1], texture[2], texture[3], shade, 0, 0, 0},
                                                   {iterate, 0x0704'1004 | sampling, 0x0708'0185});
        // The state: a word that says which follow, by their bits, and then those
        std::map<unsigned, Words> parts{{0, {front}},
                                        {6, {nothing.at >> 4 | nothing.size << 27, 0, pixel.at >> 4 | pixel.size << 27}},
                                        {7, {clip[0], clip[1]}},
                                        {8, {bits(viewport[0]), bits(viewport[1]), bits(viewport[2]), bits(viewport[3]), bits(viewport[4]), bits(viewport[5])}},
                                        {10, {outputs}},
                                        {12, {cull}},
                                        {14, {coordinates}},
                                        {15, {halves}}};
        for (const auto& [bit, value] : state_words)
            parts[bit] = {value};
        Words words{0};
        for (const auto& [bit, part] : parts) {
            words[0] |= 1u << bit;
            words.insert(words.end(), part.begin(), part.end());
        }
        const std::uint32_t block = put(words);
        const auto state = small({block, static_cast<std::uint32_t>(words.size() - 1), 0, 0}, {0x0700'0103});
        stream.insert(stream.end(), {0x4000'0000 | state.at >> 4, state.size << 27 | 0x2000});
        const std::uint32_t copy = shader(corners_program);
        const auto fetch = small({put(vertices), 7, 32, 0, copy, 0, 0, 0}, {0x6780'0070, 0x2F01'81A3, 0x0304'0185});
        stream.insert(stream.end(), {0x81C0'0000 | shape << 26 | static_cast<std::uint32_t>(indices.size()), put(indices), 0x0100'0000, 0, fetch.at >> 4, 0x100 | fetch.size});
    }
    // The last that was drawn, but so many times: its places by the vertex and its colours by the copy
    void repeat(const Words& vertices, const Words& colours, std::uint32_t indices) {
        const std::uint32_t copy = shader({kStart, {0x3800'0521, 0x8F00'0000}, {0x3800'0521, 0x8F08'0080}, kEmitVertex});
        const auto fetch = small({put(vertices), 3, 32, 16, put(colours), 3 | 4 << 8, 0, 0, copy, 0, 0, 0},
                                 {0x6780'0070, 0x2F01'81A3, 0x6782'0270, 0x2F05'81A3, 0x0308'0185});
        std::uint32_t* const words = &stream[stream.size() - 6];
        words[0] += indices * (static_cast<std::uint32_t>(colours.size()) / 4 - 1);
        words[3] = indices;
        words[4] = fetch.at >> 4;
        words[5] = 0x100 | fetch.size;
    }
    // What the target holds, as a texture. from: another place that holds the same
    Words held(std::uint32_t from) const { return {2u << 6 | 2u << 3, 3u << 29 | 0x0Cu << 24 | (kWidth - 1) << 12 | (kHeight - 1), from, 0x8000'0000u}; }
    std::uint32_t at(unsigned x, unsigned y) { return memory().word(picture + 4 * (y * kWidth + x)); }
    Renderer::Command command() {
        stream.push_back(0xC000'0000);
        const std::uint32_t first = background.empty() ? shader({kStart, {0x5005'0609, 2u << 28 | 1u << 14 | 0x7F}}) : shader(behind);  // black
        const auto nothing = small({}, {});
        const auto under = background.empty() ? small({first, 0, 0, 0}, {0x0700'0185})
                                              : small({0xF800, 0, 0, 0, background[0], background[1], background[2], background[3], first, 0, 0, 0},
                                                      {0x0700'0002, 0x0704'1004, 0x0708'0185});
        const std::array<std::uint32_t, 6> surface{format, picture, stride / 2 - 1, 0, least, greatest};
        std::vector<std::array<std::uint32_t, 2>> end{kStart};
        for (std::uint32_t n = 0; n < 6; n++)
            end.push_back({0xFCA0'0000 | (surface[n] >> 21 & 31) << 4 | (surface[n] >> 26) << 12, n << 21 | (surface[n] & 0x1F'FFFF)});
        end.push_back({0xFB24'0000 | gamma, 0x0120'0082 | mean});
        Words details(48, 0);
        // What the library and the driver send with every picture
        details[8] = samples ? 2 : 0;
        details[6] = 0x80;
        details[9] = 0xE9;
        details[21] = details[22] = 0x1E3C'E508;
        details[32] = bits(1.0f);
        details[33] = 0x300;  // the mask and no stencil
        details[35] = 0x188;
        details[36] = places;
        details[38] = 0x10;
        details[39] = put({shader(end), 0, 0, 0});
        details[40] = 1;
        for (const auto& [at, value] : detail_words)
            details[at] = value;
        Renderer::Command c{};
        c[1] = 3;
        c[7] = 0x0400'0000;
        c[149] = 0xA2;
        c[158] = c[159] = 0x3586'37BD;
        c[2] = nothing.at >> 4 | nothing.size << 27;
        c[4] = under.at >> 4 | under.size << 27;
        c[16] = put(details);
        c[19] = 1;
        c[148] = put(stream);
        c[142] = samples;
        c[160] = (kWidth - 1) | (kHeight - 1) << 12;
        c[165] = places;
        for (const auto& [at, value] : command_words)
            c[at] = value;
        stream.clear();
        return c;
    }
    void render() {
        const Renderer::Command c = command();
        renderer.geometry(kDirectory, c, bases);
        renderer.scene(kDirectory, c, bases);
    }
};

inline Words corner(float x, float y, float z, float w, float r, float g, float b, float a) {
    return {bits(x), bits(y), bits(z), bits(w), bits(r), bits(g), bits(b), bits(a)};
}
inline Words corners(std::initializer_list<Words> all) {
    Words out;
    for (const Words& v : all)
        out.insert(out.end(), v.begin(), v.end());
    return out;
}
// A rectangle over part of the screen, all of one colour and depth.
inline Words sheet(float left, float bottom, float right, float top, float z, float r, float g, float b, float a) {
    return corners({corner(left, bottom, z, 1, r, g, b, a), corner(right, bottom, z, 1, r, g, b, a), corner(left, top, z, 1, r, g, b, a), corner(right, top, z, 1, r, g, b, a)});
}

}  // namespace gpu_test
