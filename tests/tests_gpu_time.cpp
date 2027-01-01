// How long the GPU takes: the formula against what a kit needed, and the parts that work together.
#include <algorithm>
#include <cmath>
#include <map>
#include <string>
#include <vector>

#include "gpu_world.h"
#include "hw/gpu/gpu_parts.h"
#include "hw/gpu/gpu_queues.h"
#include "hw/gpu/gpu_time.h"
#include "hw/gpu/sgx.h"
#include "test_util.h"

namespace vitaemu {

using namespace gpu_test;

namespace {
constexpr double kDriver = 50;  // microseconds before the GPU has its work

// Whether a formula gives the microseconds that were measured, at each of the clocks
template <std::size_t N, typename Formula>
bool as_measured(const std::array<double, N>& clocks, const std::array<double, N>& took, double part,
                 const Formula& formula) {
    return std::ranges::equal(clocks, took, [&](double mhz, double measured) {
        return std::abs(static_cast<double>(formula(mhz)) / mhz - measured) <= part * measured;
    });
}

// Microseconds of own programs on the kit with its GPU at 111 and 222 MHz, from the end of the scene's commands to the
// word that the GPU writes after its geometry, and from there to the one after its picture.
constexpr std::array kKitClocks{111.0, 222.0};
using OnKit = std::array<double, 2>;

bool geometry_as_measured(const GeometryTime& time, const OnKit& took, double part, unsigned width = 960,
                          unsigned height = 544, unsigned samples = 1) {
    return as_measured(kKitClocks, {took[0] - kDriver, took[1] - kDriver}, part,
                       [&](double mhz) { return time.work(width, height, samples, mhz).clocks; });
}

bool picture_as_measured(const PictureTime& time, const OnKit& took, double part,
                         const PictureTime::Picture& picture = {960, 544, 1}) {
    return as_measured(kKitClocks, took, part, [&](double mhz) { return time.work(picture, mhz).clocks; });
}

TEST(gpu_time_of_bare_scenes) {
    struct Bare {
        unsigned width, height, samples;
        OnKit geometry, picture;
    };
    for (const Bare& b : {Bare{32, 32, 1, {321, 225}, {342, 222}},
                          {256, 256, 1, {318, 224}, {354, 230}},
                          {512, 512, 1, {360, 258}, {398, 247}},
                          {960, 544, 1, {539, 395}, {499, 303}},
                          {1024, 1024, 1, {540, 393}, {574, 340}},
                          {2048, 1024, 1, {802, 625}, {808, 450}},
                          {960, 544, 2, {678, 506}, {613, 361}},
                          {960, 544, 4, {1026, 791}, {877, 500}}}) {
        CHECK(geometry_as_measured({}, b.geometry, 0.15, b.width, b.height, b.samples));
        CHECK(picture_as_measured({}, b.picture, 0.1, {b.width, b.height, b.samples}));
    }
}

TEST(gpu_time_of_vertices) {
    struct Vertices {
        std::uint32_t draws, shapes, vertices;
        double instructions;
        OnKit took;
        unsigned bytes = 0;  // of a vertex whose shapes are in the picture, too small for a pixel
    };
    for (const Vertices& v :
         std::vector<Vertices>{{1, 100, 300, 4, {563, 406}},
                               {1, 1000, 3000, 4, {755, 502}},
                               {1, 5000, 15000, 4, {984, 616}},
                               {1, 20000, 60000, 4, {1705, 984}},
                               {1, 20000, 60000, 37, {1950, 1105}},
                               {1, 1000, 3000, 101, {1238, 743}},
                               {1, 5000, 15000, 101, {1946, 1096}},
                               {1, 20000, 60000, 101, {4077, 2168}},
                               {1, 4096, 12288, 101, {1319, 789}},
                               {1, 8192, 24576, 101, {2087, 1174}},  // four cores with a portion each, then two
                               {100, 100, 300, 101, {2681, 1470}},
                               {10, 1000, 3000, 101, {2658, 1455}},
                               {4, 5000, 15000, 101, {4073, 2169}},
                               {1000, 1, 3, 4, {1375, 907}},
                               {3000, 1, 3, 4, {3140, 1904}},
                               {1000, 10, 30, 101, {7225, 3746}},
                               {1, 5000, 15000, 4, {985, 672}, 28},
                               {1, 20000, 60000, 4, {1804, 1369}, 28},
                               {1, 20000, 60000, 37, {2026, 1430}, 28},
                               {1, 20000, 60000, 101, {4087, 2177}, 28},
                               {1, 20000, 20002, 37, {1137, 822}, 28},
                               {1, 20000, 3, 37, {856, 557}, 28}}) {  // vertices that are used again
        GeometryTime time;
        for (std::uint32_t n = 0; n < v.draws; n++) {
            time.draw({.shapes = v.shapes,
                       .vertices = v.vertices,
                       .instructions = v.instructions,
                       .tiles = v.bytes ? v.shapes : 0.0,
                       .kept = v.bytes ? v.shapes : 0,
                       .bytes = v.bytes});
        }
        CHECK(geometry_as_measured(time, v.took, 0.15));
    }
    GeometryTime sheets;
    for (unsigned n = 0; n < 16; n++)
        sheets.draw({.shapes = 2, .vertices = 4, .instructions = 4, .tiles = 557, .kept = 2, .bytes = 28});
    CHECK(geometry_as_measured(sheets, {1479, 866}, 0.05));
}

PictureTime::Draw sheet(double instructions, bool opaque = true) {
    return {.pixels = 960 * 544,
            .shapes = 2,
            .instructions = instructions,
            .tiles = 557,  // that its two triangles touch
            .opaque = opaque};
}

TEST(gpu_time_of_sheets) {
    constexpr double kAll = 960 * 544;
    auto kills = sheet(2, false);
    auto one = sheet(0);
    auto four = sheet(3);
    auto asked = sheet(13);
    kills.late = true;
    one.textures = 1;
    one.texels = 4 * kAll;
    four.textures = asked.textures = 4;
    asked.asked = 4;
    struct Sheets {
        unsigned count;
        PictureTime::Draw each;
        OnKit took;
    };
    for (const Sheets& s : std::vector<Sheets>{{1, sheet(0), {951, 521}},
                                               {8, sheet(0), {998, 542}},
                                               {16, sheet(0), {1569, 833}},  // each is looked at
                                               {1, sheet(6), {2463, 1277}},
                                               {1, sheet(18), {6050, 3054}},
                                               {1, sheet(66), {21115, 10158}},
                                               {1, sheet(17), {5731, 2902}},
                                               {1, sheet(33), {10655, 5260}},
                                               {4, sheet(2, false), {3512, 1794}},
                                               {16, sheet(2, false), {11702, 5554}},
                                               {4, sheet(18, false), {24028, 11691}},
                                               {1, kills, {2562, 1344}},
                                               {8, kills, {10408, 4899}},
                                               {1, one, {1469, 942}},
                                               {1, four, {2750, 1427}},
                                               {1, asked, {5359, 2735}}}) {
        PictureTime time;
        for (unsigned n = 0; n < s.count; n++)
            time.draw(s.each);
        CHECK(picture_as_measured(time, s.took, 0.15));
    }
    // The same texture again is still near
    PictureTime again;
    for (unsigned n = 0; n < 8; n++) {
        auto of = sheet(2, false);
        of.textures = 1;
        of.texels = n ? 0 : 4 * 1024 * 1024;
        again.draw(of);
    }
    CHECK(picture_as_measured(again, {6945, 3583}, 0.15));
    PictureTime stored;
    stored.draw(sheet(0));
    CHECK(picture_as_measured(stored, {1930, 1161}, 0.1, {.width = 960, .height = 544, .stores = 5}) &&
          picture_as_measured(stored, {2709, 1818}, 0.1, {.width = 960, .height = 544, .loads = 5, .stores = 5}));
}

TEST(gpu_time_of_small_shapes) {
    struct Shapes {
        std::uint32_t count;
        double pixels, instructions, tiles;
        OnKit took;
    };
    for (const Shapes& s : {Shapes{20000, 0, 0, 0, {1009, 594}},  // too small for a pixel
                            {20000, 160'000, 0, 170, {1667, 977}},
                            {20000, 160'000, 18, 170, {2235, 1159}},
                            {16320, 522'240, 0, 510, {1685, 997}},
                            {16320, 522'240, 18, 510, {6200, 3084}},
                            {1020, 522'240, 0, 510, {1000, 552}}}) {
        PictureTime time;
        time.draw({.pixels = s.pixels, .shapes = s.count, .instructions = s.instructions, .tiles = s.tiles});
        CHECK(picture_as_measured(time, s.took, 0.15));
    }
}

// Main memory goes with its own clock, and all that is there comes one after the other
TEST(gpu_time_in_main_memory) {
    PictureTime sheets;
    sheets.draw(sheet(3));
    for (const auto& [main, took] : {std::pair{4u, OnKit{1789, 1664}}, {8u, {3194, 3087}}})
        CHECK(picture_as_measured(sheets, took, 0.1, {.width = 960, .height = 544, .main = main}));
    PictureTime texture;
    auto from_main = sheet(2);
    from_main.textures = 1;
    from_main.main_texels = 4 * 1024 * 1024;
    texture.draw(from_main);
    CHECK(picture_as_measured(texture, {3051, 2947}, 0.1));
}

TEST(gpu_time_of_transfers) {
    using enum TransferTime::Kind;
    constexpr double kCall = 42;  // microseconds of the library and the driver
    struct Transfer {
        TransferTime what;
        OnKit took{};
    };
    for (const Transfer& t : {Transfer{{16 * 16, 4}, {130, 86}},
                              {{480 * 272, 4}, {451, 268}},
                              {{960 * 544, 4}, {1444, 946}},
                              {{960 * 544, 4, Copies, false, true}, {1495, 1357}},
                              {{960 * 544, 4, Copies, true, false}, {1584, 1368}},
                              {{960 * 544, 4, Copies, true, true}, {2772, 2856}},
                              {{960 * 544, 2}, {865, 508}},
                              {{960 * 544, 4, Fills}, {1297, 933}},
                              {{960 * 544, 4, Halves}, {2456, 1246}}}) {
        CHECK(as_measured(kKitClocks, {t.took[0] - kCall, t.took[1] - kCall}, 0.15,
                          [&](double mhz) { return t.what.clocks(mhz); }));
    }
}

// What a scene's geometry took that was asked for while a picture was drawn, until the end of its own: the more the
// pixels' programs do between two waits, the longer it takes, as many clocks at 111 MHz as at 222.
TEST(gpu_time_beside_a_picture) {
    constexpr double kWaits = 225;  // of the microkernel for one scene's geometry
    constexpr OnKit kAlone{666, 530};
    struct Beside {
        double instructions;
        std::uint32_t textures;
        unsigned height;        // of 2,048 pixels' width
        OnKit empty, vertices;  // of a scene without any, and of one with 3,000
    };
    for (const Beside& b : {Beside{6, 0, 2048, {2550, 1250}, {8719, 4466}},
                            {18, 0, 1024, {5060, 2650}, {19168, 9503}},
                            {34, 0, 512, {5150, 2700}, {}},
                            {66, 0, 256, {9900, 4840}, {}},
                            {130, 0, 128, {18900, 9750}, {}},
                            {72, 8, 256, {2400, 1360}, {6150, 3381}}}) {  // that asks for a texture every eight
        PictureTime picture;
        picture.draw({.pixels = 2048.0 * b.height,
                      .shapes = 2,
                      .instructions = b.instructions,
                      .tiles = 2.0 * b.height,
                      .textures = b.textures,
                      .asked = b.textures});
        GeometryTime geometry;
        geometry.draw({.shapes = 1000, .vertices = 3000, .instructions = 4});
        for (std::size_t n = 0; n < kKitClocks.size(); n++) {
            const double mhz = kKitClocks[n];
            const double holds = picture.work({.width = 2048, .height = 2048}, mhz).holds;
            const double empty = kAlone[n] + kWaits * holds / mhz;
            CHECK(std::abs(empty - b.empty[n]) <= 0.35 * b.empty[n]);
            const GpuWork work = geometry.work(960, 544, 1, mhz);
            const double vertices = empty + work.tasks * static_cast<double>(work.clocks) * holds / mhz;
            CHECK(!b.vertices[n] || std::abs(vertices - b.vertices[n]) <= 0.35 * b.vertices[n]);
        }
    }
}

// Microseconds of an own program on a Vita of the shops, until GXM's notification of a scene's geometry and of its
// picture, with the GPU at 111, 166 and 222 MHz: what waits for memory takes as long at each of them.
TEST(gpu_time_at_every_clock) {
    constexpr double kAll = 960 * 544;
    constexpr double kCovered = 557;
    constexpr double kBefore = 45;  // microseconds before the GPU has its work
    constexpr std::array kClocks{111.0, 166.0, 222.0};
    constexpr PictureTime::Picture kPicture{.width = 960, .height = 544, .shop = true};
    struct Sheets {
        unsigned count;
        PictureTime::Draw each;
        std::array<double, 3> picture;
    };
    const auto sheet = [](double instructions, double loads = 0, unsigned textures = 0) {
        return PictureTime::Draw{.pixels = kAll,
                                 .shapes = 2,
                                 .instructions = instructions,
                                 .loads = loads,
                                 .tiles = kCovered,
                                 .textures = textures,
                                 .texels = 4 * kAll * textures,
                                 .opaque = false};
    };
    auto opaque = sheet(2);
    opaque.opaque = true;
    for (const Sheets& s : std::vector<Sheets>{{0, {}, {517, 391, 329}},
                                               {1, opaque, {1089, 770, 689}},
                                               {8, sheet(3), {8047, 5414, 4122}},
                                               {2, sheet(50), {30439, 20327, 15284}},
                                               {2, sheet(26, 4), {16452, 11003, 8282}},
                                               {2, sheet(35, 16), {24420, 16647, 12766}},
                                               {2, sheet(47, 32), {46658, 31506, 24213}},
                                               {2, sheet(71, 64), {98936, 67067, 51336}},
                                               {2, sheet(33, 4), {20712, 13866, 10446}},
                                               {2, sheet(41, 8), {26303, 17722, 13477}},
                                               {8, sheet(2, 0, 1), {9890, 8142, 7545}},
                                               {8, sheet(14, 0, 1), {34170, 22845, 17209}}}) {
        PictureTime time;
        for (unsigned n = 0; n < s.count; n++)
            time.draw(s.each);
        for (std::size_t n = 0; n < kClocks.size(); n++) {
            const double took = static_cast<double>(time.work(kPicture, kClocks[n]).clocks) / kClocks[n];
            CHECK(std::abs(took - s.picture[n]) <= 0.15 * s.picture[n]);
        }
    }
    struct Shapes {
        std::uint32_t shapes;
        std::array<double, 3> geometry, picture;
    };
    // Triangles of 4 x 4 pixels side by side, in lines from the top
    for (const Shapes& s : std::vector<Shapes>{{0, {559, 465, 418}, {517, 391, 329}},
                                               {300, {629, 512, 457}, {545, 425, 372}},
                                               {1000, {787, 615, 534}, {562, 438, 381}},
                                               {4000, {810, 689, 633}, {860, 691, 627}},
                                               {10000, {1254, 1048, 968}, {1433, 1192, 1099}},
                                               {19000, {1754, 1534, 1474}, {2339, 1937, 1817}}}) {
        GeometryTime geometry;
        PictureTime picture;
        if (s.shapes) {
            const double tiles = 1.15 * s.shapes;
            geometry.draw({.shapes = s.shapes,
                           .vertices = 3 * s.shapes,
                           .instructions = 4,
                           .tiles = tiles,
                           .kept = s.shapes,
                           .bytes = 20});
            // They touch the tiles down to their last line, each many times
            picture.draw({.pixels = 7.8 * s.shapes,
                          .shapes = s.shapes,
                          .instructions = 2,
                          .tiles = std::min(tiles, s.shapes / 20'000.0 * kAll / 1024)});
        }
        for (std::size_t n = 0; n < kClocks.size(); n++) {
            const double first =
                static_cast<double>(geometry.work(960, 544, 1, kClocks[n]).clocks) / kClocks[n] + kBefore;
            const double then = static_cast<double>(picture.work(kPicture, kClocks[n]).clocks) / kClocks[n];
            CHECK(std::abs(first - s.geometry[n]) <= 0.2 * s.geometry[n]);
            CHECK(std::abs(then - s.picture[n]) <= 0.2 * s.picture[n]);
        }
    }
}

// Sheets whose program writes to memory, on the Vita at 222 and 111 MHz: words side by side or apart, each sheet to a
// place of its own or all to the same
TEST(gpu_time_of_writes) {
    constexpr unsigned kWide = 960;
    constexpr unsigned kHigh = 544;
    constexpr unsigned kTile = 32;
    constexpr double kAll = kWide * kHigh;
    struct Sheets {
        unsigned count, step, words;  // from pixel to pixel, and of each: words
        bool same;
        double fast, slow, part;
    };
    for (const Sheets& s : std::vector<Sheets>{{1, 1, 1, true, 6448, 7550, 0.15},
                                               {4, 1, 1, false, 23675, 27317, 0.15},
                                               {4, 2, 2, false, 43467, 49018, 0.15},
                                               {8, 2, 2, false, 87208, 98514, 0.15},
                                               {4, 4, 4, false, 96042, 110228, 0.15},
                                               {4, 4, 1, false, 67547, 76831, 0.15},
                                               {2, 8, 1, false, 75583, 84263, 0.15},
                                               {4, 2, 2, true, 16691, 24201, 0.25},
                                               {4, 4, 4, true, 42340, 51524, 0.25}}) {
        PictureTime time;
        WrittenLines written;
        std::vector<double> lines(s.count);
        for (unsigned tile = 0; tile < kWide / kTile * (kHigh / kTile); tile++) {
            written.clear();
            for (unsigned n = 0; n < s.count; n++) {
                for (unsigned at = 0; at < kTile * kTile; at++) {
                    const unsigned x = tile % (kWide / kTile) * kTile + at % kTile;
                    const unsigned y = tile / (kWide / kTile) * kTile + at / kTile;
                    // The sheets of the Vita began in the middle of a line
                    const unsigned pixel = (s.same ? 0 : n * 0x8'0000) + y * kWide + x;
                    for (unsigned w = 0; w < s.words; w++)
                        lines[n] += written.comes(4 * (pixel * s.step + s.step / 2 + w));
                }
            }
        }
        for (unsigned n = 0; n < s.count; n++) {
            time.draw({.pixels = kAll,
                       .shapes = 2,
                       .instructions = 10.0 + s.words,
                       .written = kAll * 4 * s.words,
                       .lines = lines[n],
                       .tiles = 557,
                       .opaque = false});
        }
        const double fast =
            static_cast<double>(time.work({.width = kWide, .height = kHigh, .shop = true}, 222).clocks) / 222;
        const double slow =
            static_cast<double>(time.work({.width = kWide, .height = kHigh, .shop = true}, 111).clocks) / 111;
        CHECK(std::abs(fast - s.fast) <= s.part * s.fast);
        CHECK(std::abs(slow - s.slow) <= s.part * s.slow);
    }
    // What a tile wrote is forgotten for the next, and what was long ago as well
    WrittenLines written;
    CHECK(written.comes(0x1000) && !written.comes(0x101F) && written.comes(0x1020) && !written.comes(0x1000));
    for (std::uint32_t n = 0; n < 0x4000; n++)
        written.comes(0x10'0000 + n * WrittenLines::kLine);
    CHECK(written.comes(0x1000));
    written.clear();
    CHECK(written.comes(0x1000));
}

// The same long program as it is and behind a branch that all pixels take, on the Vita at 222 MHz
TEST(gpu_time_of_programs_that_branch) {
    const auto took = [](double instructions, bool branches) {
        PictureTime time;
        time.draw({.pixels = 960 * 544,
                   .shapes = 2,
                   .instructions = instructions,
                   .tiles = 557,
                   .opaque = false,
                   .branches = branches});
        return static_cast<double>(time.work({.width = 960, .height = 544, .shop = true}, 222).clocks) / 222;
    };
    const auto close = [](double a, double b) { return std::abs(a - b) <= 0.1 * b; };
    CHECK(close(took(148, false), 22400) && close(took(160, true), 31603));
    CHECK(close(took(170, false), 26709) && close(took(182, true), 38571));
}

// Which core has most to do, on the Vita: rectangles of so many tiles, with 200 sheets of a long program, against one
// tile
TEST(gpu_time_busiest_core) {
    constexpr std::size_t kAcross = 30;
    constexpr std::size_t kDown = 17;
    struct Box {
        std::size_t wide, high;
        double took;  // as many times as one tile
    };
    for (const Box& b :
         {Box{1, 1, 1}, {2, 1, 1}, {1, 2, 2}, {2, 2, 2}, {4, 1, 1}, {1, 4, 4}, {4, 4, 4}, {8, 1, 2}, {8, 8, 16.7}}) {
        std::vector<double> work(kAcross * kDown);
        for (std::size_t y = 4; y < 4 + b.high; y++) {
            for (std::size_t x = 8; x < 8 + b.wide; x++)
                work[y * kAcross + x] = 1;
        }
        const double most = busiest_core(work, kAcross) * static_cast<double>(b.wide * b.high) / 4;
        CHECK(std::abs(most - b.took) <= 0.05 * b.took);
    }
    CHECK(busiest_core(std::vector<double>(kAcross * kDown), kAcross) == 1);
}

TEST(gpu_time_vertices_fetched) {
    const auto fetched = [](const Words& corners) {
        Words when(64);
        return vertices_fetched(corners, when);
    };
    CHECK(fetched({}) == 0);
    CHECK(fetched({0, 1, 2, 0, 1, 2, 2, 1, 3}) == 4);
    Words order(13);
    for (std::uint32_t n = 0; n < 13; n++)
        order[n] = n;
    order.push_back(1);  // still there: twelve are kept
    order.push_back(0);  // not any more
    CHECK(fetched(order) == 14);

    // As with twelve places that are filled in turn
    std::uint32_t random = 1;
    for (unsigned numbers = 8; numbers <= 64; numbers += 7) {
        Words corners(2000);
        Words places(12, UINT32_MAX);
        std::uint32_t come = 0;
        for (std::uint32_t& corner : corners) {
            random = random * 1'103'515'245 + 12'345;
            corner = (random >> 16) % numbers;
            if (std::ranges::find(places, corner) == places.end())
                places[come++ % places.size()] = corner;
        }
        CHECK(fetched(corners) == come);
    }
}

TEST(gpu_parts_together) {
    Scheduler scheduler;
    GpuParts parts(scheduler, [&] { return scheduler.now(); });
    parts.set_clock(100'000'000);  // 10,000 ps
    constexpr Picoseconds kClock = 10'000;
    std::map<std::string, Picoseconds> ended;
    const auto begin = [&](GpuPart part, const GpuWork& work, const std::string& name) {
        parts.begin(part, work, [&, name] { ended[name] = scheduler.now(); });
    };
    const auto until = [&](std::uint64_t clocks) { scheduler.advance(clocks * kClock - scheduler.now()); };
    begin(GpuPart::Geometry, {.clocks = 1000, .tasks = 0.5}, "geometry");
    begin(GpuPart::Transfers, {.clocks = 500}, "transfer");
    CHECK(throws<std::logic_error>([&] { begin(GpuPart::Geometry, {.clocks = 1}, "another"); }));
    until(1000);
    CHECK((ended == std::map<std::string, Picoseconds>{{"geometry", 1000 * kClock}, {"transfer", 500 * kClock}}));

    // Beside a picture a transfer waits for memory, and each of the geometry's tasks for those of the pixels
    CHECK(parts.holds() == 0);
    ended.clear();
    begin(GpuPart::Pixels, {.clocks = 200'000, .holds = 1000, .memory = 0.5}, "pixels");
    CHECK(parts.holds() == 1000);
    begin(GpuPart::Transfers, {.clocks = 10'000}, "transfer");
    begin(GpuPart::Geometry, {.clocks = 62'000, .tasks = 0.001}, "geometry");  // 62 of them
    until(200'999);
    CHECK((ended == std::map<std::string, Picoseconds>{{"transfer", 16'000 * kClock}, {"geometry", 125'000 * kClock}}));
    until(208'000);
    CHECK(ended["pixels"] == 201'000 * kClock && parts.holds() == 0);
    CHECK((parts.worked() == std::array{125'000 * kClock, 200'000 * kClock, 15'500 * kClock}));
    // One that begins later does so from then on, for as long as it is there
    ended.clear();
    begin(GpuPart::Geometry, {.clocks = 100'000, .tasks = 0.003}, "geometry");
    until(208'000 + 70'000);
    begin(GpuPart::Pixels, {.clocks = 4'000, .holds = 1000}, "pixels");
    until(400'000);
    CHECK(ended["pixels"] == 282'000 * kClock && ended["geometry"] == 311'000 * kClock);
    // Another clock in between, and an end that begins the next
    ended.clear();
    parts.begin(GpuPart::Pixels, {.clocks = 1'000}, [&] { begin(GpuPart::Pixels, {.clocks = 10}, "second"); });
    until(400'400);
    parts.set_clock(200'000'000);
    until(401'000);
    CHECK(ended["second"] == 400'705 * kClock);
    begin(GpuPart::Pixels, {.clocks = 1'000}, "never");
    parts.reset();
    CHECK(scheduler.events() == 0);
    until(500'000);
    CHECK(!ended.contains("never"));
}

// What the renderer makes of a scene's shapes: a sheet over a part of the picture, and shapes that nobody sees.
TEST(gpu_time_of_pictures) {
    const auto sheet = [](float right, float bottom, float w = 1) {
        Words out;
        for (const auto& [x, y] : {std::pair{-1.0f, 1.0f}, {right, 1.0f}, {-1.0f, bottom}, {right, bottom}}) {
            for (const float v : {x * w, y * w, 0.0f, w, 1.0f, 0.0f, 0.0f, 1.0f})
                out.push_back(bits(v));
        }
        return out;
    };
    struct Time {
        std::uint64_t geometry, picture;
    };
    const auto time = [](const Words& vertices, std::uint32_t cull = 0, std::array<std::uint32_t, 2> clip = {},
                         bool in_main = false) {
        Scene s(1);
        if (!in_main)
            s.in_own_memory();
        s.cull = cull;
        s.clip = clip;
        s.draw(vertices, {0, 1, 2, 2, 1, 3});
        const auto c = s.command();
        const std::uint64_t geometry = s.renderer.geometry(kDirectory, c, s.bases).clocks;
        return Time{geometry, s.renderer.scene(kDirectory, c, s.bases).clocks};
    };
    const Time all = time(sheet(1, -1));
    const Time half = time(sheet(0, -1));
    const Time over = time(sheet(3, -3));
    const Time away = time(sheet(-3, -1));
    const Time turned = time(sheet(1, -1), 1);
    const Time other = time(sheet(1, -1), 2);
    const Time behind = time(sheet(1, -1, -1));
    CHECK(all.picture > half.picture && half.picture > away.picture && all.geometry > half.geometry &&
          half.geometry > away.geometry);
    // Culled one way or the other, or behind the eye: as if they were nowhere
    CHECK((turned.picture == away.picture) != (other.picture == away.picture) &&
          (turned.picture == all.picture) != (other.picture == all.picture));
    CHECK(behind.picture == away.picture && behind.geometry == away.geometry);
    CHECK(over.picture <= all.picture && over.picture > half.picture);
    // In main memory it is what goes there that takes the time, whatever is drawn
    const Time slow = time(sheet(1, -1), 0, {}, true);
    CHECK(slow.picture > all.picture && slow.picture == time(sheet(0, -1), 0, {}, true).picture &&
          slow.geometry == all.geometry);
    // From the picture's upper edge on, down or up, until it is behind the eye: only what is in the picture counts.
    const auto through = [](float right, bool down) {
        Words out;
        for (const auto& [x, y, w] :
             {std::array{-1.0f, 1.0f, 1.0f}, {right, 1.0f, 1.0f}, {-1.0f, 3.0f, -1.0f}, {right, 3.0f, -1.0f}}) {
            for (const float v : {x * w, down || w > 0 ? y * w : 3.0f, 0.0f, w, 1.0f, 0.0f, 0.0f, 1.0f})
                out.push_back(bits(v));
        }
        return out;
    };
    const auto near = [](std::uint64_t a, std::uint64_t b) { return std::max(a, b) - std::min(a, b) <= b / 50; };
    CHECK(near(time(through(1, true)).picture, all.picture) && near(time(through(0, true)).picture, half.picture));
    CHECK(near(time(through(-0.8f, true)).picture, time(sheet(-0.8f, -1)).picture));
    CHECK(time(through(1, false)).picture == away.picture && time(through(1, false)).geometry == away.geometry);
    for (const std::uint32_t cull : {1u, 2u}) {
        const std::uint64_t whole = time(sheet(1, -1), cull).picture;
        CHECK(near(time(through(1, true), cull).picture, whole));
    }
    // The rectangle of tiles, here the first column, 32 of 80 pixels: what is in it counts, or what is not.
    const auto held = [&](std::uint32_t mode, float right) {
        return static_cast<double>(time(sheet(right, -1), 0, {mode << 30, 1}).picture);
    };
    const auto as_wide = [&](double took, float right) {
        return std::abs(took - static_cast<double>(time(sheet(right, -1)).picture)) <= 1;
    };
    CHECK(as_wide(held(0, 1), 1) && as_wide(held(2, 1), -0.2f) && as_wide(held(3, 1), 0.2f));
    CHECK(as_wide(held(2, -0.2f), -0.2f));
    CHECK(held(1, 1) < static_cast<double>(half.picture));  // not looked at
    CHECK(held(3, -0.2f) < held(3, 1) && held(3, -0.2f) < held(2, -0.2f));
}

// A program that branches takes what each pixel or vertex goes through and not what it has, however many threads draw.
TEST(gpu_time_of_branches) {
    const auto skip = [](unsigned when, unsigned by) { return op(0x1F, {{56, when}, {38, 1}, {0, by}}); };
    // p0: pa0, a whole number, is not above zero
    const auto none =
        op(0x09, {{48, 1}, {42, 1}, {40, 1}, {30, kPrimary}, {28, kImmediate}, {18, 1}, {14, 7}, {7, 0}, {0, 0}});
    constexpr unsigned kLong = 400;
    using Program = std::vector<std::array<std::uint32_t, 2>>;
    const auto with = [&](const Program& first, unsigned more, const Program& last) {
        Program out{kStart};
        out.insert(out.end(), first.begin(), first.end());
        out.insert(out.end(), more, show(0, 0));
        out.insert(out.end(), last.begin(), last.end());
        return out;
    };
    struct Time {
        double geometry, picture;
    };
    // The left part of the picture has a zero in pa0, the rest has not
    const auto time = [&](const Program& pixels, const Program& corners_program, float left, unsigned workers = 0,
                          unsigned layers = 1) {
        Scene s(workers);
        s.renderer.apart(workers != 0);
        s.plain_values();
        s.pixels = pixels;
        s.corners_program = corners_program;
        const float edge = 2 * left - 1;
        const auto part = [&](float from, float to, std::uint32_t number) {
            const auto value = std::bit_cast<float>(number);
            s.draw(corners({corner(from, -1, 0, 1, value, 0, 0, 1), corner(to, -1, 0, 1, value, 0, 0, 1),
                            corner(from, 1, 0, 1, value, 0, 0, 1), corner(to, 1, 0, 1, value, 0, 0, 1)}),
                   {0, 1, 2, 3}, 3);
        };
        for (unsigned n = 0; n < layers; n++) {
            part(-1, edge, 0);
            part(edge, 1, bits(1.0f));
        }
        const auto c = s.command();
        const auto geometry = static_cast<double>(s.renderer.geometry(kDirectory, c, s.bases).clocks);
        const auto picture = static_cast<double>(s.renderer.scene(kDirectory, c, s.bases).clocks);
        s.renderer.finish();
        return Time{geometry, picture};
    };
    const Program usual = Scene().corners_program;
    const Program end{show(0, 0), kEnd};
    const auto picture = [&](const Program& program, float left = 0.5f, unsigned workers = 0) {
        return time(program, usual, left, workers).picture;
    };
    const auto close = [](double a, double b) { return std::abs(a - b) <= 0.01 * b; };
    const double brief = picture(with({none, show(0, 0)}, 0, end));
    const double all = picture(with({none, show(0, 0)}, kLong, end));
    CHECK(all > 2 * brief);
    const Program always = with({none, skip(0, kLong + 1)}, kLong, end);
    const Program some = with({none, skip(1, kLong + 1)}, kLong, end);  // those with a zero
    const auto near = [](double a, double b) { return std::abs(a - b) <= 0.03 * b; };
    // Six tiles of a picture of 80 x 48 for four cores, which get them in turns: the first core has most of the pixels,
    // 1,536 of 3,840. Of those from 40 on the second has most, 1,024, and of those from 64 on the third, 512.
    const double skipped = picture(always);
    const double full = picture(some, 0.0f);
    CHECK(skipped >= brief && near(skipped, brief));
    CHECK(near(full - skipped, (all - brief) * PictureTime::kApart * 1536 / 960));
    CHECK(near(picture(some, 0.5f), skipped + (full - skipped) * 1024 / 1536));
    CHECK(near(picture(some, 0.8f), skipped + (full - skipped) * 512 / 1536));
    for (const unsigned workers : {1u, 4u})
        CHECK(picture(some, 0.8f, workers) == picture(some, 0.8f));
    // What is opaque is only worked out where it is seen, here too
    CHECK(close(time(some, usual, 0.5f, 0, 5).picture, picture(some, 0.5f)));
}

// Commands of the driver's: what a transfer leaves behind is not there before its time, and to be
// forgotten waits until it is.
TEST(gpu_time_kick) {
    World w;
    Diagnostics diag;
    Scheduler scheduler;
    Sgx gpu(w.bus, diag, scheduler, [&] { return scheduler.now(); });
    std::vector<bool> lines{false};
    gpu.on_interrupt = [&](bool level) {
        if (lines.back() != level)
            lines.push_back(level);
    };
    GpuMemory memory = w.memory();
    const std::uint32_t host = w.put(Words(16));
    const std::uint32_t ring = w.put(Words(2));
    const std::uint32_t commands = w.put(Words(8 * 256));
    const std::uint32_t control = w.put(Words(64));
    const std::uint32_t program = w.put({0, 0, 0, 0, control});
    memory.set_word(control + 0x04, host);
    memory.set_word(control + 0x08, ring);
    memory.set_word(control + 0xB4, commands);
    gpu.write(0xC84, 4, kDirectory);
    gpu.write(0xA68, 4, program);
    gpu.write(0x130, 4, 0x4000);  // its event is an interrupt
    gpu.write(0x8AC0, 4, 1);
    // A fill of 4 x 4 pixels, twice, with a status word each
    const std::uint32_t to = w.put(Words(16));
    const std::uint32_t status = w.put(Words(2));
    const std::uint32_t pointers = w.put(Words(2));
    const std::uint32_t transfers = w.put(Words(2 * 64));
    const std::uint32_t context = w.put({0, 0, static_cast<std::uint32_t>(kDirectory), transfers, pointers});
    for (std::uint32_t n = 0; n < 2; n++) {
        Words c(64);
        c[0] = 256;
        const Words fill{0x4000'0000 | 6 << 16 | 16,
                         to,
                         0x5000'0000 | 6 << 16 | 16,
                         to,
                         0x6000'0010,
                         0x1111'1111 * (n + 1),
                         0,
                         4u << 13 | 4,
                         0x8000'0000};
        c[3] = static_cast<std::uint32_t>(fill.size());
        std::ranges::copy(fill, c.begin() + 4);
        c[55] = 1;
        c[56] = status + 4 * n;
        c[57] = 7;
        memory.write(transfers + 256 * n, c.data(), 256);
        memory.set_word(commands + 32 * n, 0x0C1);
        memory.set_word(commands + 32 * n + 12, context);
    }
    memory.set_word(commands + 64, 0x113);
    memory.set_word(ring, 3);
    gpu.write(0x8AC8, 4, 1);
    if (diag.stopped())
        throw std::runtime_error(diag.report().detail);
    // The command to forget comes to its turn while the first one is done: that ends first, and
    // the second begins only after the answer
    CHECK(memory.word(status) == 0 && memory.word(ring + 4) == 2 && memory.word(host + 8) == 0 && lines.size() == 1);
    const Picoseconds one = TransferTime{16, 4, TransferTime::Kind::Fills}.clocks(111) * (1'000'000 / 111);
    scheduler.advance(one - 1);
    CHECK(memory.word(status) == 0 && lines.size() == 1);
    scheduler.advance(1);
    CHECK(memory.word(status) == 7 && memory.word(status + 4) == 0 && memory.word(ring + 4) == 3 &&
          memory.word(host + 8) == 1 && (lines == std::vector<bool>{false, true}));
    gpu.write(0x134, 4, 0x4000);
    scheduler.advance(one);
    CHECK(memory.word(status + 4) == 7 && (lines == std::vector<bool>{false, true, false, true}) &&
          scheduler.events() == 0 && memory.word(to) == 0x2222'2222);
    CHECK(!diag.stopped());
}

}  // namespace

}  // namespace vitaemu
