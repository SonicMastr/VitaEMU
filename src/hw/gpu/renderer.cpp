#include "hw/gpu/renderer.h"

#include <algorithm>
#include <bit>
#include <bitset>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <format>
#include <functional>
#include <iterator>
#include <numeric>
#include <optional>
#include <ranges>
#include <span>
#include <thread>
#include <tuple>
#include <unordered_set>
#include <utility>

#include "common/numbers.h"
#include "core/ram_gate.h"
#include "hw/gpu/fence.h"
#include "hw/gpu/lanes.h"
#include "hw/gpu/planes.h"
#include "hw/gpu/surface.h"
#include "hw/gpu/workers.h"

namespace vitaemu {

namespace {
// A geometry command, in words, and the details of its picture, which it points at.
constexpr unsigned kFlags = 1, kBackground = 2, kDetails = 16, kTarget = 19, kSamples = 142, kStream = 148,
                   kScreen = 160, kPlaces = 165;
// Samples: a bit for twice as many across, one for twice as many down.
constexpr std::uint32_t kFirst = 1, kTwoSamples = 0x4000'0000, kFourSamples = 0xC000'0000;
constexpr unsigned kVisibilityAt = 0, kDepthBase = 5, kDepthControl = 27, kDepthAt = 28, kDepthStart = 32,
                   kStencilStart = 33, kTileProgram = 39, kTileData = 40, kConversions = 52;
constexpr std::uint32_t kMaskStart = 0x100;  // of the word that has the stencil's start
constexpr std::uint32_t kDepthKept = 6;      // of the depth control: read before the scene, written after it
constexpr unsigned kCounters = 0x4000;       // of visibility
constexpr unsigned kDiscard = 2, kMaskUpdate = 3, kDepthReplace = 5;  // pass types; below them opaque and translucent

// Of the tiler's word about hidden surfaces.
constexpr std::uint32_t kStencilTest = 0x100, kTwoSided = 0x800, kVisibility = 0x4000, kLines = 0x38000,
                        kSetVisible = 0x4'0000, kDepthStays = 0x10'0000, kNoShader = 0x20'0000;
// Of the same word: the polygon modes that lines, points and triangles as their sides or corners
// have, whether the last pixel of a line is filled as well, and where the width less one starts.
// Points have three modes, by what tells the place in them: it goes up, is always 0, or goes down.
constexpr std::uint32_t kAsLines = 0x8000, kPlaceUp = 0x1'0000, kAsPoints = 0x1'8000, kPlaceDown = 0x2'0000,
                        kSidesAsLines = 0x2'8000, kCornersAsPoints = 0x3'0000, kLastPixel = 0x8'0000;
constexpr unsigned kWidthAt = 28;
constexpr std::uint32_t kUnnamedFront = 0x400;  // a bit of it that nothing sets
// Of the bias word: an index, then units and slope. Between them is the number of a pass that a program may give its
// draws, 0 from Sony's library: what it parts is worked out apart, and the picture is the same.
constexpr std::uint32_t kBiasKnown = 0x03FF'FFFF;
constexpr std::uint32_t kNoViewport = 0x1'0000;  // of the cull word: the vertices are on the screen already
constexpr std::uint32_t kLeastW = 0x8000,
                        kDepthByW = 0x4000;    // of the same: there is a least w; the depth is made from 1 / w
constexpr std::uint32_t kCutSides = 0x8'0000;  // of the same: sides that cutting made are drawn too, where sides are
// Two bits more: the corner of a triangle whose colours all of it has, or 0 if each has its own. Sony's library leaves
// that to the shaders. In a strip it is counted as the strip has them, each second triangle's too, which nobody
// measured.
constexpr unsigned kFlatAt = 17;
constexpr std::uint32_t kCullKnown =
    0x3 | kLeastW | kDepthByW | kNoViewport | kCutSides | 3u << kFlatAt;  // 0x3: which side is culled
// What a vertex has, beside its place and texture coordinates: a bit for each plane that it gives its distance to, and
// more for a point's size, its fog and its colours.
constexpr std::uint32_t kPlanes = 0xFF, kSize = 0x100, kFog = 0x200, kColour1 = 0x400, kColour0 = 0x800;
constexpr std::uint32_t kTilesAtTheEnd = 0x2000;   // a block of its own, for the tiler: what the end of a scene covers
constexpr std::uint32_t kNoOutputs = 0x00FF'E000;  // no vertex has these

// What the runs of a program did, on whatever threads.
struct Tally {
    std::atomic<std::uint64_t> lanes, instructions, loads, written, lines;
    void add(const UsseMachine::Ran& ran) {
        lanes += ran.lanes;
        instructions += ran.instructions;
        loads += ran.loads;
    }
    double each(std::uint64_t all) const {
        return static_cast<double>(all) / static_cast<double>(std::max<std::uint64_t>(lanes, 1));
    }
};

// The first of a vertex's values after its place and its colours. Those are held as bytes at each corner.
constexpr unsigned end_of_colours(std::uint32_t outputs) {
    return 4 + (outputs & kColour0 ? 4 : 0) + (outputs & kColour1 ? 4 : 0);
}
float in_a_byte(float v) {
    // NOLINTNEXTLINE(bugprone-incorrect-roundings): lround gives another number just below a half
    return v > 0 ? static_cast<float>(static_cast<int>(std::min(v, 1.0f) * 255 + 0.5f)) / 255 : 0;
}
constexpr unsigned kFogRegisters = 2;  // that a vertex has for its fog, of which only the first counts
constexpr std::uint32_t kClipKnown[2] = {0xC0FF'00FF, 0x00FF'00FF};

// The registers that the driver sets for the tiler with every command, as it always does.
constexpr unsigned kDivided = 143, kPrimitiveControl = 7, kTilerControl = 147, kCutControl = 149, kTileSampling = 158,
                   kRedirect = 161;
constexpr std::uint32_t kPrimitives = 0x0400'0000, kTilerKnown = 0x02C8'0000, kCutting = 0xA2,
                        kTileSamples = 0x3586'37BD;
constexpr unsigned kTiles = 7;               // of the details:
constexpr std::uint32_t kWaits = 0x4'0000;   // of a command of a stream that starts a program: until that says so
constexpr std::uint32_t kEveryTile = 0x100;  // those that nothing was drawn in are gone through too
// The words of the details that have one value in all that the library sends.
constexpr struct {
    unsigned at;
    std::uint32_t value, loose;                // bits that may be set
} kAlways[] = {{6, 0x80, 0},                   // the pixel back end
               {7, 0, kEveryTile | 0xF'0000},  // of a picture that is drawn in parts; its first pass
               {9, 0xE9, 0},                   // the bias of a whole scene
               {21, 0x1E3C'E508, 0},
               {22, 0x1E3C'E508, 0},  // what counts as standing on edge
               {35, 0x188, 0},
               {38, 0x10, 0}};

constexpr unsigned kFilter = 42;  // nine words: how the pixel back end makes a picture smaller, 0 for the mean

constexpr unsigned kLanes = UsseMachine::kLanes, kTile = Renderer::kTile;
constexpr int kFine = 16;          // steps of a pixel that a corner is moved to
constexpr int kInPoint = 64;       // as a vertex's value: across the point that the pixel is in, and one more down it
constexpr int kInPicture = 128;    // the same: across a background, from 0 to 1, and one more down it
constexpr float kGuard = 8192.0f;  // corners further out than this are cut off first
constexpr float kMostPoint = 511.0f;  // the widest point that there is

unsigned samples_of(std::uint32_t word) {
    if (word && word != kTwoSamples && word != kFourSamples)
        throw GpuUnknown("a picture with " + hex_number(word) + " for its samples");
    if (!word)
        return 1;
    return word == kTwoSamples ? 2 : 4;
}

// Its texture coordinates as a background has them given: two floats, and no texture
constexpr std::uint32_t kPlaceInPicture = 0x0240'000F;

// Registers that a PDS program fills, for one that then runs once. Where they end, be that further than there are any.
unsigned fill(GpuView& memory, const PdsProgram& program, std::span<std::uint32_t> all) {
    const auto registers = all.first(UsseMachine::kRegisters);
    unsigned end = 0;
    for (const PdsLoad& load : program.loads) {
        const auto to = registers.subspan(std::min<std::size_t>(load.reg, registers.size()));
        asking(kAsksLoads,
               [&] { memory.read(load.at.known(), to.data(), std::min<std::size_t>(load.words, to.size()) * 4); });
        end = std::max(end, load.reg + load.words);
    }
    for (const PdsGiven& given : program.given) {
        if (given.reg < registers.size())
            registers[given.reg] = given.value.known();
        end = std::max(end, given.reg + 1);
    }
    return end;
}

// The registers that a vertex is given
std::bitset<UsseMachine::kRegisters> given_registers(const PdsProgram& program) {
    std::bitset<UsseMachine::kRegisters> out;
    for (const PdsLoad& load : program.loads) {
        if (load.reg + load.words > out.size())
            throw GpuUnknown("a vertex with too many registers");
        for (unsigned n = 0; n < load.words; n++)
            out.set(load.reg + n);
    }
    for (const PdsGiven& given : program.given) {
        if (given.reg >= out.size())
            throw GpuUnknown("a vertex with too many registers");
        out.set(given.reg);
    }
    return out;
}

// What a program leaves in memory
void leave(GpuView& view, const UsseMachine::Write& what) {
    if (what.at % what.size)
        throw GpuUnknown("a program that writes " + std::to_string(what.size) + " bytes to " + hex_number(what.at));
    view.write(what.at, what.value, what.size);
}

// Which of the counters of visible samples a primitive has
std::uint32_t counter_of(std::uint32_t front, std::uint32_t bias) { return (front >> 12 & 3) << 12 | (bias & 0xFFF); }
}  // namespace

// What a draw's pixels need, all of it the same for each of them.
struct Renderer::Shading {
    struct Input {
        int value = -1;  // where among a vertex's floats it starts, or -1; 0 is the pixel's place on the screen with
                         // its depth and 1 / w, kInPoint that in a point, kInPicture in a background
        unsigned channels = 0;                // that are wanted of it
        unsigned given = 0;                   // that there are
        UsseFormat format = UsseFormat::F32;  // and how: bytes, 16-bit or 32-bit floats
        const Texture* texture = nullptr;
        int place = -1;        // of the texture; -1: the pixel's own place on the screen
        unsigned divisor = 0;  // of its coordinates: which of them they are divided by, if any
        bool cube = false;
        bool value_inside = false, place_inside = false;  // never taken outside of the triangle ("centroid")
        bool own = false;     // no texture but what the picture's own surface has at the pixel's place
        unsigned coarse = 0;  // 1: that surface is half as large as the picture, each of its pixels for 2 x 2
        Texture::As as = Texture::As::Stored;
        Texture::Share share;    // of the texel that is wanted
        unsigned registers = 0;  // that it takes
    };
    bool shades = true;
    bool late = false;        // the program says which pixels stay, or how deep they are
    bool needs_there = true;  // what it gives depends on the colour that is there
    bool plain = false;       // it gives one colour, or none, whatever comes in
    bool reads_memory = false, writes_memory = false;
    bool asks_side = false;  // it is another one for triangles that are seen from behind
    std::shared_ptr<const UsseProgram> program;
    std::uint64_t number = 0;  // of the program with these uniforms
    bool sprites = false;      // one of the inputs is the place in a point
    bool inside = false;       // one of them is not to be taken outside of the triangle
    bool asks_again = false;   // two of them have a value between the corners in common
    bool own = false;          // one of the inputs is
    bool as_it_was = false;    // and is all that comes out: the program changes nothing
    bool pieces = false;       // its pixels look at their neighbours (after the textures are there)
    std::uint64_t look = 0;    // the same for all that give the same colours at the same place
    UsseMachine::Uniforms uniforms{};
    std::vector<const Texture*> textures;
    std::vector<Input> inputs;
    // If it asks where it runs, what program and uniforms are on each pipe, those of the first core first
    struct OnPipe {
        std::shared_ptr<const UsseProgram> program;
        UsseMachine::Uniforms uniforms{};
    };
    std::vector<OnPipe> pipes;
    // The same for each number that the samples it runs for can make, if it asks for them: a bit for each.
    // For a background only those of one sample, for each of which it runs by itself.
    std::vector<OnPipe> per_sample;
    // What is to run once for all pixels but asks which tile they are in, so that it runs for every tile,
    // and what it finds. `uniforms` are what it leaves for the first tile.
    std::shared_ptr<const UsseProgram> each_tile;
    UsseMachine::Uniforms before{};
    std::uint32_t width = 0, height = 0;  // of a background

    std::unique_ptr<Tally> tally;  // in a picture that is timed by what its programs did

    // near: the textures that the picture has read before, to which its own are added. tallied: after it was drawn
    PictureTime::Draw time(const Draw& draw, bool opaque, std::unordered_set<const Texture*>& near,
                           const Tally* tallied = nullptr) const {
        PictureTime::Draw out{.pixels = tallied ? static_cast<double>(tallied->lanes) : draw.pixels,
                              .shapes = draw.seen,
                              .instructions = tallied
                                                  ? tallied->each(tallied->instructions)
                                                  : static_cast<double>(program->instructions.size() - program->added),
                              .loads = tallied ? tallied->each(tallied->loads) : 0,
                              .written = tallied ? static_cast<double>(tallied->written) : 0,
                              .lines = tallied ? static_cast<double>(tallied->lines) : 0,
                              .tiles = std::min(draw.tiles, draw.within),
                              .asked = static_cast<std::uint32_t>(textures.size()),
                              .late = late,
                              .opaque = opaque,
                              .branches = program->branches};
        const auto reads = [&](const Texture* from) {
            const double all = double{1} * from->width * from->height;
            out.textures++;
            if (all > 0 && near.insert(from).second) {
                (from->in_main ? out.main_texels : out.texels) +=
                    std::min(out.pixels, all) * static_cast<double>(from->stored) / all;
            }
        };
        for (const Texture* texture : textures)
            reads(texture);
        for (const Input& input : inputs) {
            if (input.texture)
                reads(input.texture);
        }
        return out;
    }
};

struct Renderer::Triangle {
    std::uint32_t front, stencil;  // of the face that is seen
    std::uint32_t index;           // of its visibility counter, the low bits
    Shading* shading;
    bool behind;                   // it is seen from there
    int x[3], y[3];                // in steps of a sixteenth of a pixel, clockwise
    int left, top, right, bottom;  // pixels, the last ones included
    const State* kept_out;         // that names tiles which it is not in, or nullptr
    bool flat;                     // the same w everywhere, a power of two
    // A line has two sides: from the first corner to the second, and beside it one through the
    // third that runs back. It has the samples between those from the first corner's column on,
    // or its line if it is one that stands, up to that of the second, which has none.
    enum Kind : std::uint8_t { Filled, Lying, Standing } kind;
    std::pair<int, int> ends(int sample) const {  // the first and the last pixel along it that have their sample there
        const int* const at = kind == Standing ? y : x;
        return {(at[0] - sample + kFine - 1) >> 4, (at[1] - sample - 1) >> 4};
    }
    Between between;        // the corners that these have their values at:
    float w[3];             // 1 / w
    std::size_t values_at;  // in the portion's
    const float* values;    // the same three for whatever is interpolated, over w
    unsigned held;          // how many those are in all; the last six of a point tell the place in it, if anything asks
    DepthPlane depth;
};

// Some shapes of a picture that follow each other, for one thread to make triangles of. Its lists keep the room that
// they have.
struct Renderer::Portion {
    std::size_t draw = 0, shapes = 0;  // the first one's draw, and how many there are
    unsigned first = 0;                // and its number in that
    std::vector<Triangle> triangles;
    std::vector<float> values;
    // Those of each tile, in order: of tile n from starts[n] up to starts[n + 1]
    std::vector<const Triangle*> binned;
    std::vector<std::uint32_t> starts;
    std::vector<std::pair<std::uint32_t, const Triangle*>> in_tiles;  // the same by triangle: tiles
    bool masked = false;                                              // some pixel may be
    std::vector<std::pair<std::uint32_t, bool>> sets;  // visibility counters, and whether they are only set
    // Of set_up: the values of corners, and where those that are left and kept start; which sides
    // of the triangle each corner lies on (bit n is the one across from corner n); and a
    // triangle's corners, when its sides or corners are drawn.
    std::vector<float> corners;
    std::vector<std::size_t> corners_left, corners_kept;
    std::vector<std::uint8_t> sides_of;
    std::vector<float> values_from;
};

struct Renderer::Picture {
    unsigned width = 0, height = 0;
    unsigned words = 1;         // of the output registers that make one pixel
    unsigned samples = 1;       // of a pixel
    bool every = false;         // memory gets all of those, not their mean
    bool halved = false;        // memory gets the mean of 2 x 2 pixels, which have one sample each
    bool asks_samples = false;  // a triangle's program asks for which of them it runs
    // How much finer than the pixels the samples lie
    unsigned fine_x() const { return samples == 4 ? 2 : 1; }
    unsigned fine_y() const { return samples > 1 ? 2 : 1; }
    std::array<int, 4> sample_x{}, sample_y{};  // where they are, in sixteenths of the pixel
    float depth = 1;
    std::uint32_t stencil = 0;
    bool mask = true;     // where nothing says otherwise
    bool masked = false;  // some pixel may be masked
    ColourSurface colour;
    DepthSurface surface;
    // Of the depth in memory: every part of it is written, not only where something is drawn; and, of a
    // picture that is drawn in parts, what the ones before have left there, and what is there afterwards
    bool every_tile = false;
    std::shared_ptr<const DepthParts> depths_before;
    std::shared_ptr<DepthParts> depths_after;
    unsigned depth_parts_across() const { return (width * fine_x() + kTile - 1) / kTile; }
    std::size_t depth_parts() const {
        return std::size_t{depth_parts_across()} * ((height * fine_y() + kTile - 1) / kTile);
    }
    Addr directory = 0;
    bool reads_memory = false, writes_memory = false;
    bool tallied = false;                          // it is drawn at once, and then timed by what its programs did
    std::vector<double> work;                      // of each tile then, line by line: instructions
    std::atomic<std::uint32_t>* counts = nullptr;  // of visible samples, for each counter those of the four cores
    // The chip's tiles are 32 x 32 samples: how many pixels that is
    unsigned chip_wide() const { return kTile / fine_x(); }
    unsigned chip_high() const { return kTile / fine_y(); }
    // The core that draws the one of these with a pixel: they take turns, line by line, as on the chip for as
    // long as none of them is behind the others.
    unsigned core_of(unsigned x, unsigned y) const {
        return (y / chip_high() * ((width + chip_wide() - 1) / chip_wide()) + x / chip_wide()) % UsseMachine::kCores;
    }
    Shading background;
    std::vector<Shading> shadings;
    std::span<const Portion> portions;  // its triangles, those of one before those of the next
    std::size_t tiles() const { return std::size_t{(width + kTile - 1) / kTile} * ((height + kTile - 1) / kTile); }
    std::uint64_t number = 0;  // greater from one to the next
    std::uint64_t look = 0;    // the same for pictures that are alike but for their background and triangles
    bool repeats = false;      // a tile can be told by what it is drawn from, and leaves nothing but colours
};

// A picture, and all that it needs until it is drawn.
struct Renderer::Job {
    Picture picture;
    Shading none;  // for what only changes the mask or the depth
    struct Counter {
        std::uint32_t number;
        std::array<std::uint32_t, UsseMachine::kCores> address{};  // each core has a table of its own
        std::array<std::uint8_t*, UsseMachine::kCores> at{};       // nullptr: there is no memory
        bool set = false;                                          // to 1 rather than added to
    };
    std::vector<std::atomic<std::uint32_t>> counts;
    std::map<std::uint32_t, Counter> counters;  // those that are used, by their number
    std::vector<Draw> draws;
    struct Shaded {
        Shading* shading = nullptr;
        Shading* behind = nullptr;   // for the triangles that are seen from there, if that is another one
        std::exception_ptr failure;  // which only matters if one of its triangles is seen
    };
    std::vector<Shaded> shaded;  // for each draw
    TextureCache::Later later;
    std::vector<std::shared_ptr<const Texture>> textures;

    // While it is drawn apart
    std::uint64_t number = 0;
    bool quick = false, begun = false, done = false;
    std::vector<std::uint8_t*> places, closed;  // pages that it changes, and with those that it reads
    // The latter by what is closed: all of a page, a part, or nothing but that it has to stay as it is until it is read
    std::vector<std::uint8_t*> whole, kept;
    std::vector<ram_gate::Part> parts;
    bool loaded = false;                // so that the last ones are open again
    std::vector<const Texture*> loads;  // textures that it changes
    std::vector<std::uint64_t> after;   // the pictures that have to be drawn first
    std::vector<const Turn*> turns;     // and those who still copy what was there before

    // Of pages in their order
    static bool share(const std::vector<std::uint8_t*>& a, const std::vector<std::uint8_t*>& b) {
        for (auto x = a.begin(), y = b.begin(); x != a.end() && y != b.end();) {
            if (*x == *y)
                return true;
            ++(*x < *y ? x : y);
        }
        return false;
    }
    bool follows(const Job& other) const {
        const auto changes = [](const Job& one, const Job& of) {
            return std::ranges::any_of(one.loads, [&](const Texture* t) {
                return std::ranges::any_of(of.textures, [&](const auto& has) { return has.get() == t; });
            });
        };
        // Whoever has a texture that one before it still has to load has to load it too (TextureCache::get).
        return share(places, other.closed) || share(closed, other.places) || changes(*this, other);
    }
};

class Renderer::Turn : public ram_gate::Turn {
public:
    Turn(std::shared_ptr<Alive> alive, std::vector<std::uint8_t*> pages)
        : alive_(std::move(alive)), pages_(std::move(pages)) {}
    Turn(const Turn&) = delete;
    Turn& operator=(const Turn&) = delete;
    Turn(Turn&&) = delete;
    Turn& operator=(Turn&&) = delete;
    ~Turn() override {
        const std::shared_lock lives(alive_->mutex);
        Renderer* const of = alive_->renderer;
        if (!of)
            return;
        {
            const std::lock_guard lock(of->mutex_);
            std::erase(of->turns_, this);
            for (const std::unique_ptr<Job>& job : of->jobs_)
                std::erase(job->turns, this);
        }
        of->more_.notify_all();
        of->drawn_.notify_all();
    }
    void copy(void* to, const std::uint8_t* from, std::size_t size) override {
        {
            const std::shared_lock lives(alive_->mutex);
            if (Renderer* const of = alive_->renderer) {
                std::unique_lock lock(of->mutex_);
                of->drawn_.wait(lock, [&] { return after.empty(); });
            }
        }
        // The pages may be closed for pictures that wait for this turn.
        const std::uint8_t* const inside = ram_gate::inside(const_cast<std::uint8_t*>(from));
        std::memcpy(to, inside ? inside : from, size);
    }
    const std::vector<std::uint8_t*>& pages() const { return pages_; }

    std::vector<std::uint64_t> after;  // the pictures that have to be drawn first

private:
    std::shared_ptr<Alive> alive_;
    std::vector<std::uint8_t*> pages_;  // in their order
};

struct Renderer::Tile {
    static constexpr unsigned kSamples = 4;
    using Covered = std::array<std::uint32_t, kTile>;  // line by line, a bit for each pixel

    // The pixels that a program runs for: eights of the tile's lines of which something is
    // covered. Where pixels look at their neighbours they come as whole pieces of 8 x 2 (lanes.h).
    struct Group {
        static constexpr unsigned kMost = kLanes / 8;
        unsigned count = 0;
        std::array<std::uint8_t, kMost> line{}, first{};

        void add(unsigned of_line, unsigned from) {
            line[count] = static_cast<std::uint8_t>(of_line);
            first[count++] = static_cast<std::uint8_t>(from);
        }
        unsigned lanes() const { return count * 8; }
        // Calls work(first lane, line, first pixel of the line) for each of them
        template <typename Work>
        void eights(const Work& work) const {
            for (unsigned n = 0; n < count; n++)
                work(n * 8, line[n], first[n]);
        }
    };

    UsseMachine machine;
    // For each sample of the pixels
    struct alignas(32) Sample {
        std::array<std::uint32_t, kTile * kTile * 2> colour;  // the second half: what else 8 bytes hold
        std::array<float, kTile * kTile> depth;
        std::array<std::uint8_t, kTile * kTile> stencil, mask;
    };
    std::optional<GpuView> view;  // for programs that read memory or write to it
    std::array<Sample, kSamples> sample{};
    std::array<Covered, kSamples> covered{};
    std::array<Covered, kSamples>
        shape{};  // the same before the program takes any away, where an input is to be taken inside
    std::array<int, kSamples> sample_x{}, sample_y{};     // of the picture
    Group group;                                          // that the program ran for last
    WrittenLines written;                                 // by programs, in this tile
    double work = 0, opaque_work = 0, opaque_pixels = 0;  // for the time of a picture that is tallied
    void worked(const Triangle* triangle, double lanes, double instructions);
    Covered parted{};                         // where not one shape alone gave all the samples what is there
    std::uint32_t inside[kSamples][kTile]{};  // of the triangle at hand, line by line
    float texels[4][kLanes]{};
    unsigned words = 1;                      // of a pixel
    unsigned samples = 1;                    // that are used
    std::vector<const Triangle*> triangles;  // of this tile, in order
    TilePlane w{};                           // of the triangle at hand in this tile, and all of its values
    std::vector<TilePlane> planes;
    // Of each of these the first one with the same values at the corners, which is the same everywhere: only that one
    // is there. repeats: some have one before them.
    std::vector<std::uint8_t> first_like;
    bool repeats = false;
    const ColourSurface* surface = nullptr;
    unsigned wide = kTile, high = kTile;        // pixels of the chip's tiles, of which up to four are in this one
    std::array<unsigned, 4> cores{};            // that draw these
    const UsseProgram* program = nullptr;       // that runs, with these
    UsseMachine::Uniforms* uniforms = nullptr;  // which only a program that runs once writes to
    UsseMachine::Uniforms of_tile{};            // if they are not the same in all tiles
    std::uint32_t name_of(unsigned x, unsigned y) const {
        return y / high * high / 16 << 8 | x / wide * wide / 16;
    }  // of the chip's tile at a pixel

    // The pixels of these lines, an even one to an odd one, where they are covered. The pixels of
    // a triangle do not lie over each other, so those of all lines can be done together. after is
    // called for a sample of the group each time the program has run for it, and may take pixels away.
    template <typename After>
    void shade(Shading& shading, const Triangle* triangle, unsigned x, unsigned y, unsigned first, unsigned last,
               const After& after);
    // The same for those of these columns, with the program and the uniforms at hand
    template <typename After>
    void shade_on(Shading& shading, const Triangle* triangle, unsigned x, unsigned y, unsigned first, unsigned last,
                  std::uint32_t columns, const After& after);
    template <typename After>
    void shade_samples(Shading& shading, const Triangle* triangle, unsigned x, unsigned y, unsigned first,
                       unsigned last, const After& after);
    template <typename After>
    void place(unsigned k, const After& after);
    // Calls work() with one group after the other of the pixels whose bits are set.
    template <typename Bits, typename Work>
    void groups(const Shading& shading, unsigned first, unsigned last, std::uint32_t columns, const Bits& bits,
                const Work& work);
    // The colours that they get where those of one sample are there
    void run(const Shading& shading, const Triangle* triangle, unsigned x, unsigned y, const Sample& there);
    // What pixels are to leave in memory, once it is known that they stay: the chip only shades an opaque
    // pixel when nothing opaque lies over it any more.
    struct Held {
        UsseMachine::Write what;
        std::uint16_t pixel;
        std::uint8_t samples;  // a bit for each that it is seen at
    };
    std::vector<Held> held;
    void hold(
        unsigned samples);  // what the program gave the group's pixels, as far as they are covered at these samples
    void hide();            // the covered pixels lie over what is held: that is gone
    void leave_held(std::size_t from);
    // Triangles whose tests are done, in order, and that wait for their colours: where a later one gives all of a
    // pixel's colour whatever is there, the programs of those below it need not run for it.
    struct Waiting {
        const Triangle* triangle;
        unsigned first, last;  // lines
        std::size_t at;        // in `waiting_lines`: those of each sample, one after the other
    };
    std::vector<Waiting> waiting;
    std::vector<std::uint32_t> waiting_lines, seen_lines;  // what is covered, and what of that stays in sight
    void wait(const Triangle& triangle, unsigned first, unsigned last);
    void part(const Shading& shading, unsigned first, unsigned last);  // by what is covered in these lines
    bool covers(const Shading& shading) const;                         // it leaves nothing of what is there
    void shade_waiting(unsigned x, unsigned y);
    bool same_in_all(unsigned line) const;  // this line and the next

    // All that the colours of a tile follow from, once its background is there. False if it is
    // too much to be worth it, or if more than colours comes of it.
    bool describe(const Picture& picture);
    std::vector<std::uint32_t> key;
};

namespace {
// How many values the kinds of texture coordinates have: all vertex programs of the 3.65
// firmware agree on it, and have only these.
unsigned coordinate_values(unsigned kind) {
    switch (kind) {
    case 1: return 2;
    case 3: return 3;
    case 7: return 4;
    default: throw GpuUnknown("texture coordinates of kind " + std::to_string(kind));
    }
}
}  // namespace

struct Renderer::Hand {
    explicit Hand(unsigned count) : workers(count) {
        for (unsigned n = 0; n < workers.count(); n++)
            tiles.push_back(std::make_unique<Tile>());
    }
    Workers workers;
    std::vector<std::unique_ptr<Tile>> tiles;  // one for each worker
    std::vector<Portion> portions;             // of the picture at hand
};

struct Renderer::Vertices {
    Draw draw;
    bool begun = false;  // whether there is a draw at all, if its command is wrong
    std::array<std::uint32_t, 6> words{};
    std::vector<PdsNumbers> numbers;
    PdsProgram fetch;
    bool together = false;  // whether that is for all vertices, or for the first one
    std::shared_ptr<const UsseProgram> program;
    std::vector<const Texture*> textures;
    std::shared_ptr<Same> same;
    std::vector<unsigned> halves;  // the values that are kept as 16-bit floats
    std::bitset<UsseMachine::kRegisters> given;
    GeometryTime::Draw work;
    std::unique_ptr<Tally> tally;     // of a program that branches
    std::uint32_t shapes_before = 0;  // when the first of those began that are worked out together with it
    std::size_t groups() const { return (numbers.size() + kLanes - 1) / kLanes; }
    // The program that fetches for a vertex, and its rows of data
    std::uint32_t starts() const { return (words[4] & 0x0FFF'FFFF) << 4; }
    unsigned rows() const { return words[5] & 0xFF; }

    // Of the line that it is in
    std::vector<InPicture> shapes;
    std::size_t next = 0, left = 0;  // of its groups: the next one, and how many are not done
    bool numbered = false, measured = false;
    std::exception_ptr failure;  // of the first group that failed
    std::size_t failed = SIZE_MAX;
};

struct Renderer::Corners {
    UsseMachine machine;
    std::optional<GpuView> view;  // of the geometry at hand
    // Of number()
    std::vector<std::uint8_t> raw;
    std::vector<std::uint32_t> own, known, order;
};

// The draws of a geometry command. While the thread that runs the console still reads the later ones, others work on
// those before, and last of all each is taken into the target, in their order: that comes out as if one had done it
// all.
struct Renderer::Line {
    Renderer& renderer;
    Target* target = nullptr;
    std::vector<Page>* pages = nullptr;
    Addr directory = 0;
    GeometryTime time;
    const std::function<bool(unsigned)> on = [this](unsigned worker) { return step(worker); };
    std::mutex mutex;                                         // of all that follows
    std::deque<Vertices> draws;                               // which stay where they are
    std::size_t to_number = 0, to_work_out = 0, to_take = 0;  // the first ones for which that is still to do
    bool taking = false;
    std::atomic<bool> done{true};
    std::exception_ptr failure;  // of the first draw that failed, after which none is taken
    std::size_t corners = 0;
    bool others = false;  // whether other threads have begun

    // There is one for all commands: another thread may still look whether there is something to do when all is done.
    explicit Line(Renderer& of) : renderer(of) {}
    void begin(Target& of, std::vector<Page>* needs, Addr where) {
        target = &of;
        pages = needs;
        directory = where;
        time = {};
    }
    std::uint64_t clocks() const { return work().clocks; }
    GpuWork work() const {
        return time.work((target->screen & 0xFFF) + 1, (target->screen >> 12 & 0xFFF) + 1, samples_of(target->samples),
                         renderer.mhz_);
    }

    void add(Vertices&& of) {
        constexpr std::size_t kFew = 1024;  // corners that are done before another thread is awake
        corners += of.words[0] & 0x3F'FFFF;
        {
            const std::lock_guard lock(mutex);
            draws.push_back(std::move(of));
            done = false;
        }
        if (!others && corners > kFew && renderer.corner_workers_->count() > 1) {
            others = true;
            renderer.corner_workers_->begin(on);
        }
    }
    // Does something for one of the draws, if there is anything to do just now
    bool step(unsigned worker) {
        std::unique_lock lock(mutex);
        if (done)
            return false;
        if (to_number < draws.size()) {
            Vertices& of = draws[to_number++];
            lock.unlock();
            try {
                renderer.number(of, worker, directory);
            } catch (...) {
                of.failure = std::current_exception();
            }
            lock.lock();
            of.numbered = true;
            of.next = of.failure ? of.groups() : 0;
            of.left = of.groups() - of.next;
            if (!of.left)
                finish(of, lock);
            return true;
        }
        for (std::size_t n = to_work_out; n < to_number; n++) {
            Vertices& of = draws[n];
            if (!of.numbered)
                continue;
            if (of.next == of.groups()) {
                to_work_out += n == to_work_out;
                continue;
            }
            constexpr std::size_t kAtOnce = 4;
            const std::size_t first = of.next;
            const std::size_t count = std::min(kAtOnce, of.groups() - first);
            of.next += count;
            lock.unlock();
            std::exception_ptr failed;
            std::size_t group = first;
            try {
                for (; group < first + count; group++)
                    renderer.work_out(of, worker, group, directory);
            } catch (...) {
                failed = std::current_exception();
            }
            lock.lock();
            if (failed && group < of.failed) {
                of.failure = failed;
                of.failed = group;
            }
            of.left -= count;
            if (!of.left)
                finish(of, lock);
            return true;
        }
        return false;
    }
    // Whoever does the last vertices of a draw also measures it, and takes what is ready by then.
    void finish(Vertices& of, std::unique_lock<std::mutex>& lock) {
        if (!of.failure) {
            lock.unlock();
            measure(*target, of.draw, pages ? &of.shapes : nullptr);
            lock.lock();
        }
        of.measured = true;
        if (taking)
            return;
        taking = true;
        while (!failure && to_take < draws.size() && draws[to_take].measured) {
            Vertices& first = draws[to_take];
            lock.unlock();
            take(first);
            lock.lock();
            failure = first.failure;
            to_take++;
        }
        taking = false;
        done = failure || to_take == draws.size();
    }
    void take(Vertices& of) {
        const std::size_t number = target->draws.size();
        const std::size_t so_far = pages ? pages->size() : 0;
        Draw& draw = target->draws.emplace_back(std::move(of.draw));
        if (of.failure)
            return;
        if (pages)
            take_memory(*target, number, of.shapes, *pages);
        of.work.tiles = draw.tiles;
        of.work.kept = draw.seen;
        of.work.bytes = GeometrySize::kPlace + draw.bytes;
        if (of.tally && of.tally->lanes)
            of.work.instructions = of.tally->each(of.tally->instructions);
        draw.began = clocks();
        time.draw(of.work);
        draw.ended = clocks();
        for (std::size_t p = so_far; pages && p < pages->size(); p++)
            (*pages)[p].clocks = draw.at((*pages)[p].shape);
    }
    // Returns when all so far are in the target, or throws what was thrown for the first that failed.
    void catch_up() {
        for (unsigned idle = 0; !done;) {
            if (step(0)) {
                idle = 0;
            } else {
                Crew::pause(idle);
            }
        }
        const std::exception_ptr failed = failure;
        drop();
        if (failed)
            std::rethrow_exception(failed);
    }
    void drop() {
        if (std::exchange(others, false))
            renderer.corner_workers_->end(failure || !done);  // or nobody has anything in hand
        const std::lock_guard lock(mutex);
        draws.clear();
        to_number = to_work_out = to_take = corners = 0;
        taking = false;
        done = true;
        failure = nullptr;
    }
};

Renderer::Renderer(Bus& bus, unsigned workers) : bus_(bus), alive_(std::make_shared<Alive>()) {
    alive_->renderer = this;
    constexpr unsigned kMost = 24;
    constexpr unsigned kMostSmall = 4;  // a small picture has no more tiles
    const unsigned threads = std::thread::hardware_concurrency();
    hands_ = {
        std::make_unique<Hand>(workers ? workers : std::clamp(threads * 3 / 4, 1u, kMost)),
        std::make_unique<Hand>(workers ? std::min(workers, kMostSmall) : std::clamp(threads / 2, 1u, kMostSmall))};
    corner_workers_ = std::make_unique<Crew>(
        workers ? workers : std::clamp(std::thread::hardware_concurrency() * 2 / 5, 1u, 8u), urgent_);
    for (unsigned n = 0; n < corner_workers_->count(); n++)
        corner_machines_.push_back(std::make_unique<Corners>());
    line_ = std::make_unique<Line>(*this);
    for (const auto& hand : hands_)
        hand->workers.give_way(urgent_);
    textures_.wait = [this](std::uint64_t picture) { wait_for_loads(std::min(picture, handed_)); };
}
Renderer::~Renderer() {
    {
        const std::lock_guard lock(mutex_);
        stop_ = true;
    }
    more_.notify_all();
    for (std::thread& artist : artists_) {
        if (artist.joinable())
            artist.join();  // once all is drawn
    }
    const std::lock_guard lock(alive_->mutex);
    alive_->renderer = nullptr;
}

void Renderer::reset() {
    wait_for(handed_);
    {
        const std::lock_guard lock(mutex_);
        failure_ = nullptr;
    }
    targets_.clear();
    textures_.clear();
    programs_.clear();
    kept_tiles_.clear();
    kept_words_ = 0;
    looks_.clear();
}

void Renderer::state_block(GpuView& memory, State& state, const PdsProgram& from) {
    // A word that says what follows, then those words.
    constexpr unsigned kMost = 25;
    std::array<std::uint32_t, UsseMachine::kRegisters> words{};
    const unsigned count = fill(memory, from, words);
    if (!count || count > kMost)
        throw GpuUnknown("a state block of " + std::to_string(count) + " words");
    const std::uint32_t what = words[0];
    if (what == kTilesAtTheEnd)
        return;
    unsigned n = 1;
    const auto next = [&] { return n < count ? words[n++] : throw GpuUnknown("a state block that is too short"); };
    const auto take = [&](unsigned bit, std::uint32_t& to) {
        if (what >> bit & 1)
            to = next();
    };
    take(0, state.front);
    take(1, state.bias);
    take(2, state.stencil);
    for (unsigned k = 0; k < 3; k++)
        take(3 + k, state.back[k]);
    if (what >> 6 & 1) {
        for (std::uint32_t& w : state.shader)
            w = next();
    }
    if (what >> 7 & 1) {
        for (std::uint32_t& w : state.clip)
            w = next();
    }
    if (what >> 8 & 1) {
        for (float& v : state.viewport)
            v = std::bit_cast<float>(next());
    }
    std::uint32_t none = 0;  // the two words that the library keeps at 0
    take(9, none);
    take(10, state.outputs);
    if (what >> 11 & 1)
        state.least_w = std::bit_cast<float>(next());
    take(12, state.cull);
    take(13, none);
    take(14, state.coordinates);
    take(15, state.halves);
    if (state.halves >> 10 || what >> 16 || none || state.coordinates >> 30 || (state.clip[0] & ~kClipKnown[0]) ||
        (state.clip[1] & ~kClipKnown[1])) {
        throw GpuUnknown("state " + hex_number(what) + " with " + hex_number(state.halves) + " " + hex_number(none) +
                         " " + hex_number(state.clip[0]) + " " + hex_number(state.clip[1]));
    }
}

void Renderer::spread(const UsseMachine::Uniforms& uniforms, Elsewhere& elsewhere) {
    if (!elsewhere.empty())
        return;
    for (std::uint32_t n = 1; n < UsseMachine::kCores * UsseMachine::kPipes; n++) {
        UsseMachine::Uniforms& there = elsewhere.emplace_back(uniforms);
        there[UsseMachine::kPipe] = n % UsseMachine::kPipes;
        there[UsseMachine::kCore] = n / UsseMachine::kPipes;
    }
}

void Renderer::run_once(GpuView& memory, const CodeBases& bases, std::uint32_t shader, UsseMachine::Uniforms& uniforms,
                        Elsewhere& elsewhere, std::shared_ptr<const UsseProgram>* each_tile) {
    const ProgramCache::Known known = programs_.get(memory, bases, shader, true);
    const UsseProgram& program = *known.program;
    if (program.textures)
        throw GpuUnknown("a texture that is read once for all pixels");
    if (program.asks_sample || program.asks_side)
        throw GpuUnknown("a program that runs once and asks for which sample or side");
    if (program.writes)
        throw GpuUnknown("a program that runs once and writes to memory");
    if (program.asks_place || (program.asks_tile && (!each_tile || program.asks_where)))
        throw GpuUnknown("a program that runs once and asks for the place of a pixel");
    if (program.asks_where)  // every pipe has uniforms of its own, and runs it for them
        spread(uniforms, elsewhere);
    UsseMachine& machine = corner_machines_[0]->machine;
    if (program.asks_tile) {
        *each_tile = known.program;
        machine.temporary[kUsseTile][0] = 0;
    }
    machine.run(program, uniforms, {}, 1, &memory, false);
    for (UsseMachine::Uniforms& there : elsewhere)
        machine.run(program, there, {}, 1, &memory, false);
}

std::vector<const Texture*> Renderer::textures_of(GpuView& memory, const UsseProgram& program,
                                                  const UsseMachine::Uniforms& uniforms, const Elsewhere& elsewhere,
                                                  TextureCache::Later* later) {
    std::vector<const Texture*> out;
    for (const UsseInstruction& op : program.instructions) {
        if (op.operation == UsseInstruction::Operation::Texture) {
            TextureWords texture;
            std::copy_n(&uniforms[op.source[1].reg], 4, texture.begin());
            for (const UsseMachine::Uniforms& there : elsewhere) {
                if (!std::equal(texture.begin(), texture.end(), &there[op.source[1].reg]))
                    throw GpuUnknown("a texture that depends on where a program runs");
            }
            out.push_back(&textures_.get(memory, texture, later));
        }
    }
    return out;
}

namespace {
template <std::size_t N>
std::array<std::uint32_t, N> commands(GpuView& memory, std::uint32_t at) {
    return asking(kAsksCommands, [&] { return memory.words<N>(at); });
}
}  // namespace

GpuWork Renderer::geometry(Addr directory, const Command& command, const CodeBases& bases, std::vector<Page>* pages) {
    Target& target = targets_[{directory, command[kTarget]}];
    if (command[kFlags] & kFirst)
        target = {};
    target.screen = command[kScreen];
    target.samples = command[kSamples];
    target.places = command[kPlaces];
    const unsigned samples = samples_of(target.samples);
    target.size.divide(command[kDivided], command[kDivided + 1], samples == 4 ? 2 : 1, samples > 1 ? 2 : 1);
    textures_.next_scene();      // what it reads may have changed since the last picture
    textures_.conversions = {};  // which come with the picture
    if (command[kPrimitiveControl] != kPrimitives || (command[kTilerControl] & ~kTilerKnown) ||
        command[kCutControl] != kCutting || command[kTileSampling] != kTileSamples ||
        command[kTileSampling + 1] != kTileSamples || command[kRedirect] || command[kRedirect + 1]) {
        throw GpuUnknown("a tiler set up with " + hex_number(command[kPrimitiveControl]) + " " +
                         hex_number(command[kTilerControl]) + " " + hex_number(command[kCutControl]) + " " +
                         hex_number(command[kTileSampling]) + " " + hex_number(command[kRedirect]));
    }
    GpuView memory(bus_, directory);
    for (const auto& corners : corner_machines_)
        corners->view.reset();
    std::uint32_t at = command[kStream];
    bool changed = false;
    Line& line = *line_;
    line.begin(target, pages, directory);
    struct Drop {
        void operator()(Line* l) const { l->drop(); }
    };
    const std::unique_ptr<Line, Drop> leave(&line);  // after an exception others may still be at it
    std::shared_ptr<Same> same;
    std::uint32_t shapes_before = target.size.shapes();
    const auto next_draw = [&] {
        Vertices of{.same = same};
        of.work.changed = std::exchange(changed, false);
        try {
            draw(memory, bases, target, commands<6>(memory, at), of);
        } catch (...) {
            line.catch_up();  // one before it may have failed as well
            if (of.begun)
                target.draws.push_back(std::move(of.draw));
            throw;
        }
        same = of.same;
        of.shapes_before = shapes_before;
        // What it leaves in memory is not for those before it, and it is there for those that follow.
        if (!of.program->writes) {
            line.add(std::move(of));
            return;
        }
        line.catch_up();
        of.shapes_before = target.size.shapes();
        number(of, 0, directory);
        for (std::size_t n = 0; n < of.groups(); n++)
            work_out(of, 0, n, directory);
        measure(target, of.draw, pages ? &of.shapes : nullptr);
        line.take(of);
        shapes_before = target.size.shapes();
    };
    constexpr unsigned kLongest = 1'000'000;
    for (unsigned n = 0; n < kLongest; n++) {
        const std::uint32_t word = commands<1>(memory, at)[0];
        if (word == 0xC000'0000) {
            line.catch_up();
            return line.work();
        }
        switch (word >> 28) {
        case 0x0:
        case 0x1:
        case 0x2:
        case 0x3:  // go on elsewhere
            at = word << 2;
            break;
        case 0x4:
        case 0x6: {  // run a program that sets something up
            const std::uint32_t how = commands<1>(memory, at + 4)[0];
            const std::uint32_t starts = (word & 0x0FFF'FFFF) << 4;
            if (how & kWaits) {
                line.catch_up();
                line.time.fence(run_on_every_pipe(memory, bases, starts, how >> 27));
                shapes_before = target.size.shapes();
                textures_.next_scene();  // what later vertices read may have changed
                at += 8;
                break;
            }
            const PdsProgram program = run_pds(memory, starts, how >> 27);
            if ((how & 0xF000) == 0x2000) {
                state_block(memory, target.state, program);
            } else if ((how & 0xF000) == 0xE000) {
                fill(memory, program, target.uniforms);
                for (UsseMachine::Uniforms& there : target.elsewhere)
                    fill(memory, program, there);
                if (program.has_shader)
                    run_once(memory, bases, program.shader, target.uniforms, target.elsewhere);
            } else {
                throw GpuUnknown("a state command " + hex_number(how));
            }
            changed = true;
            same = nullptr;
            at += 8;
            break;
        }
        case 0x8:
        case 0x9:
        case 0xA:
        case 0xB:
            next_draw();
            at += 24;
            break;
        default: throw GpuUnknown("a geometry command " + hex_number(word));
        }
    }
    throw GpuUnknown("a geometry stream without an end");
}

namespace {
enum DrawnShape { Triangles = 0, Lines = 1, Points = 2, Strip = 3, Fan = 4, Marked = 5 };
}

void Renderer::draw(GpuView& memory, const CodeBases& bases, Target& target, const std::array<std::uint32_t, 6>& words,
                    Vertices& of) {
    const unsigned shape = words[0] >> 26 & 15;
    const unsigned count = words[0] & 0x3F'FFFF;
    const State& state = target.state;
    // The same few indices again and again: a copy of the shape each time
    const unsigned each = words[3] ? words[3] : count;
    if (shape > Marked || (words[2] & 0x0E00'0000) || (shape == Marked && (count % 4 || each % 4)))
        throw GpuUnknown(std::format("a primitive 0x{:08x} 0x{:08x} 0x{:08x}", words[0], words[2], words[3]));
    // Only points have a use for a size.
    const bool sized = state.outputs & kSize;
    const bool two_sided = state.front & kTwoSided;
    // Lines and points have polygon modes of their own, triangles are filled or drawn as lines or
    // points by others.
    const auto fits = [&](std::uint32_t front) {
        const std::uint32_t mode = front & kLines;
        if (front & kUnnamedFront)
            return false;
        if (shape == Lines)
            return mode == kAsLines;
        if (shape == Points)
            return mode == kAsPoints || mode == kPlaceUp || mode == kPlaceDown;
        return !mode || mode == kSidesAsLines || mode == kCornersAsPoints;
    };
    const bool any_side = shape == Lines || shape == Points;  // which have none, whatever the state says
    if (!fits(state.front) || (two_sided && !any_side && !fits(state.back[0])) || (shape == Points && !sized) ||
        (state.outputs & kNoOutputs) || (state.cull & ~kCullKnown) ||
        ((state.cull & kCutSides) && (any_side || ((state.front | (two_sided ? state.back[0] : 0)) & kLines))) ||
        (state.bias & ~kBiasKnown) || (two_sided && (state.back[1] & ~kBiasKnown))) {
        throw GpuUnknown("a primitive with " + hex_number(state.front) + ", " + hex_number(state.bias) + ", " +
                         hex_number(state.outputs) + " and " + hex_number(state.cull));
    }

    // The distance to each plane has a place of its own, but a program writes those that it gives one behind the other.
    const std::uint32_t planes = state.outputs & kPlanes;
    if (planes & (planes + 1))
        throw GpuUnknown("clip planes of which one is left out: " + hex_number(state.outputs));

    Draw& draw = of.draw;
    of.begun = true;
    of.words = words;
    // The library sets bit 0 for a draw that was worked out before (sceGxmDrawPrecomputed). It is not of the address.
    const std::uint32_t indices = of.words[1] &= ~1u;
    draw.state = state;
    if (any_side)  // else it is a triangle, with the three that a draw starts with
        draw.ends = shape == Lines ? 2 : 1;
    draw.stride = 4 + (state.outputs & kColour0 ? 4 : 0) + (state.outputs & kColour1 ? 4 : 0) +
                  (state.outputs & kFog ? kFogRegisters : 0);
    std::vector<unsigned>& halves = of.halves;
    for (unsigned n = 0; n < 10; n++) {
        if (const unsigned kind = state.coordinates >> (3 * n) & 7) {
            for (const unsigned end = draw.stride + coordinate_values(kind); draw.stride < end; draw.stride++) {
                if (state.halves >> n & 1)
                    halves.push_back(draw.stride);
            }
        }
    }
    // In memory a colour is four bytes and the fog one value.
    draw.bytes = 4 * draw.stride - 16 - (state.outputs & kColour0 ? 12 : 0) - (state.outputs & kColour1 ? 12 : 0) -
                 (state.outputs & kFog ? 4 * (kFogRegisters - 1) : 0) - 2 * static_cast<unsigned>(halves.size());
    // What is not interpolated comes last: a point's size, then the distances in the order of their planes.
    draw.values = draw.stride - 4;
    draw.size_at = draw.stride;
    draw.stride += sized ? 1 : 0;
    draw.planes_at = draw.stride;
    draw.planes = static_cast<unsigned>(std::popcount(planes));
    draw.stride += draw.planes;
    if (draw.stride > state.outputs >> 24) {
        throw GpuUnknown("a vertex of " + std::to_string(state.outputs >> 24) + " values that should be " +
                         std::to_string(draw.stride));
    }

    // Its corners are read by whoever numbers them.
    const std::uint32_t size = std::min(count, each) * (words[2] >> 24 & 1 ? 4 : 2);
    asking(kAsksIndices, [&] {
        for (std::uint32_t done = 0; done < size; done += GpuView::kPage - (indices + done) % GpuView::kPage)
            memory.page(indices + done);
    });
    // What a vertex is given: by one run for all of them, whose numbers are left open, or by one for each.
    std::optional<PdsProgram> together =
        PdsProgram::together_by_default ? run_pds_for_vertices(memory, of.starts(), of.rows()) : std::nullopt;
    of.together = together.has_value();
    if (together) {
        of.fetch = std::move(*together);
    } else {
        PdsNumbers first{};
        if (size) {
            asking(kAsksIndices, [&] { memory.read(indices, first.data(), size / std::min(count, each)); });
            first[0] = (first[0] + words[2]) & 0xFF'FFFF;
        }
        of.fetch = run_pds_for_vertex(memory, of.starts(), of.rows(), first);
    }
    const PdsProgram& fetch = of.fetch;
    if (!fetch.has_shader || !fetch.inputs.empty())
        throw GpuUnknown("a vertex program that does not start one");
    of.program = programs_.get(memory, bases, fetch.shader, false).program;
    const UsseProgram& program = *of.program;
    if (program.asks_sample || program.asks_side)
        throw GpuUnknown("a vertex program that asks for which sample or side it runs");
    if (program.asks_place || program.asks_tile)
        throw GpuUnknown("a vertex program that asks for the place of a pixel");
    if (program.asks_where && target.elsewhere.empty()) {
        spread(target.uniforms, target.elsewhere);
        of.same = nullptr;
    }
    of.textures = textures_of(memory, program, target.uniforms, target.elsewhere, nullptr);
    if (!of.same)
        of.same = std::make_shared<Same>(Same{target.uniforms, target.elsewhere});
    // Registers that nothing is loaded into are 0, whoever had the machine before.
    of.given = given_registers(fetch);

    of.work.instructions = static_cast<double>(program.instructions.size() - program.added);
    of.tally = program.branches ? std::make_unique<Tally>() : nullptr;
}

void Renderer::number(Vertices& of, unsigned worker, Addr directory) {
    Corners& scratch = *corner_machines_[worker];
    if (!scratch.view)
        scratch.view.emplace(bus_, directory);
    const std::array<std::uint32_t, 6>& words = of.words;
    Draw& draw = of.draw;
    const unsigned shape = words[0] >> 26 & 15;
    const unsigned count = words[0] & 0x3F'FFFF;
    const unsigned each = words[3] ? words[3] : count;
    const std::uint32_t offset = words[2] & 0xFF'FFFF;  // is added to each index
    // Each vertex once, in the order in which they come up.
    const bool wide = words[2] >> 24 & 1;  // 32 bits each, of which 24 count
    std::vector<std::uint8_t>& raw = scratch.raw;
    raw.resize(std::size_t{std::min(count, each)} * (wide ? 4 : 2));
    asking(kAsksIndices, [&] { scratch.view->read(words[1], raw.data(), raw.size()); });
    const unsigned once = std::min(count, each);  // what one copy has
    std::vector<std::uint32_t>& own = scratch.own;
    std::vector<std::uint32_t>& known = scratch.known;
    std::vector<std::uint32_t>& order = scratch.order;
    own.resize(once);
    if (wide) {
        for (unsigned n = 0; n < once; n++)
            own[n] = raw[4 * n] | raw[4 * n + 1] << 8 | raw[4 * n + 2] << 16;
    } else {
        for (unsigned n = 0; n < once; n++)
            own[n] = raw[2 * n] | raw[2 * n + 1] << 8;
    }
    if (shape == Marked) {  // each fourth is no vertex, but which sides are there
        for (unsigned all = 3; all < count; all += 4) {
            const std::uint32_t sides = own[all % each];
            if (sides & ~0x700u)
                throw GpuUnknown("a triangle whose sides are marked by " + hex_number(sides));
            draw.sides.push_back(static_cast<std::uint8_t>(sides >> 8));
        }
        unsigned kept = 0;
        for (unsigned n = 0; n < once; n++) {
            if (n % 4 != 3)
                own[kept++] = own[n];
        }
        own.resize(kept);
    }
    const unsigned corners_each = shape == Marked ? each / 4 * 3 : each;
    const unsigned corners = shape == Marked ? count / 4 * 3 : count;
    // For each number one more than the place of its vertex, or 0. Those of the copies before are
    // not above where the copy at hand began.
    std::uint32_t most = 0;
    for (const std::uint32_t one : own)
        most = std::max(most, one);
    known.assign(corners ? std::size_t{most} + 1 : 0, 0);
    order.resize(corners);
    std::vector<PdsNumbers>& numbers = of.numbers;
    std::uint32_t found = 0;  // so many vertices
    for (unsigned first = 0, copy = 0; first < corners; first += corners_each, copy++) {
        const unsigned many = std::min(corners_each, corners - first);
        const std::uint32_t began = found;
        numbers.resize(std::size_t{began} + many);  // as many as there can be
        // Without branches, which would follow no pattern
        for (unsigned n = 0; n < many; n++) {
            const std::uint32_t vertex = own[n];
            const std::uint32_t place = known[vertex];
            const bool is_new = place <= began;
            numbers[found] = {(vertex + offset) & 0xFF'FFFF, copy};
            found += is_new;
            const std::uint32_t now = is_new ? found : place;
            known[vertex] = now;
            order[first + n] = now - 1;
        }
    }
    numbers.resize(found);
    draw.vertices.resize(numbers.size() * draw.stride);
    draw.places.resize(numbers.size());
    for (unsigned first = 0; first < corners; first += corners_each) {  // each copy is a shape of its own
        const unsigned many = std::min(corners_each, corners - first);
        const unsigned whole = many - many % draw.ends;
        const auto from = order.begin() + first;
        if (shape != Strip && shape != Fan) {
            draw.corners.insert(draw.corners.end(), from, from + whole);
        } else if (many > 2) {
            const std::size_t so_far = draw.corners.size();
            draw.corners.resize(so_far + std::size_t{many - 2} * 3);
            std::uint32_t* to = draw.corners.data() + so_far;
            for (unsigned n = 0; n + 2 < many; n++, to += 3) {
                const unsigned turned = shape == Strip && (n & 1);  // every second one of a strip runs the other way
                to[0] = from[shape == Fan ? 0 : n + turned];
                to[1] = from[n + 1 - turned];
                to[2] = from[n + 2];
            }
        }
    }
    of.work.shapes = static_cast<std::uint32_t>(draw.corners.size() / draw.ends);
    known.assign(found, 0);  // now for when each came
    of.work.vertices = vertices_fetched(order, known);
}

void Renderer::work_out(Vertices& of, unsigned worker, std::size_t number, Addr directory) {
    Draw& draw = of.draw;
    const UsseProgram& program = *of.program;
    Corners& corners = *corner_machines_[worker];
    if (!corners.view)
        corners.view.emplace(bus_, directory);
    GpuView& view = *corners.view;
    UsseMachine& machine = corners.machine;
    const std::size_t first = number * kLanes;
    const unsigned lanes = static_cast<unsigned>(std::min<std::size_t>(kLanes, of.numbers.size() - first));
    for (std::size_t r = 0; r < program.primaries; r++) {
        if (!of.given[r])
            machine.primary[r].fill(0);
    }
    for (unsigned v = 0; v < draw.stride; v++)
        machine.output[v].fill(0);
    const std::span<const PdsNumbers> numbers = std::span(of.numbers).subspan(first, lanes);
    // What so many vertices from a lane on are given by one run
    const auto give = [&](const PdsProgram& run, std::size_t from_lane, std::size_t many) {
        for (const PdsLoad& load : run.loads) {
            // Mostly the next vertex is in the same page as the last one.
            std::array<std::uint32_t, UsseMachine::kRegisters> words{};
            std::uint8_t* page = nullptr;
            std::uint8_t* steady = nullptr;
            std::uint32_t page_at = 0;
            const std::uint32_t size = load.words * 4;
            for (std::size_t lane = from_lane; lane < from_lane + many; lane++) {
                const std::uint32_t at = load.at.with(numbers[lane]);
                const std::uint32_t inside = at % GpuView::kPage;
                const std::uint8_t* from = nullptr;
                if (inside + size <= GpuView::kPage) {
                    if (!page || at - inside != page_at) {
                        page_at = at - inside;
                        page = asking(kAsksLoads, [&] { return view.page(at); });
                        steady = ram_gate::steady(page, GpuView::kPage);
                    }
                    from = steady ? steady + inside : ram_gate::readable(page + inside, size);
                } else {
                    asking(kAsksLoads, [&] { view.read(at, words.data(), size); });
                    from = reinterpret_cast<const std::uint8_t*>(words.data());
                }
                for (unsigned w = 0; w < load.words; w++)
                    std::memcpy(&machine.primary[load.reg + w][lane], from + 4 * w, 4);
            }
        }
        for (const PdsGiven& given : run.given) {
            for (std::size_t lane = from_lane; lane < from_lane + many; lane++)
                machine.primary[given.reg][lane] = given.value.with(numbers[lane]);
        }
    };
    if (of.together) {
        give(of.fetch, 0, lanes);
    } else {
        for (std::size_t lane = 0; lane < lanes; lane++) {
            const PdsProgram own = run_pds_for_vertex(view, of.starts(), of.rows(), numbers[lane]);
            if (own.shader != of.fetch.shader || given_registers(own) != of.given)
                throw GpuUnknown("vertices of one draw with different programs or registers");
            give(own, lane, 1);
        }
    }
    // The cores take turns after so many shapes, counted here as if each vertex began one, and in a core the
    // pipes after so many vertices as go through this machine at once.
    const std::size_t pipe =
        GeometrySize::core_of(of.shapes_before, static_cast<std::uint32_t>(first)) * UsseMachine::kPipes +
        number % UsseMachine::kPipes;
    UsseMachine::Ran ran;
    machine.add_to(of.tally ? &ran : nullptr);
    machine.run(program, of.same->elsewhere.empty() || !pipe ? of.same->uniforms : of.same->elsewhere[pipe - 1],
                of.textures, lanes, &view, false);
    machine.add_to(nullptr);
    if (of.tally)
        of.tally->add(ran);
    for (const UsseMachine::Write& what : machine.writes())
        leave(view, what);
    const unsigned colours_end = end_of_colours(draw.state.outputs);
    for (unsigned lane = 0; lane < lanes; lane++) {
        float* const to = &draw.vertices[(first + lane) * draw.stride];
        for (unsigned v = 0; v < draw.stride; v++)
            to[v] = std::bit_cast<float>(machine.output[v][lane]);
        for (const unsigned v : of.halves)
            to[v] = from_half(to_half(to[v]));
        for (unsigned v = 4; v < colours_end; v++)
            to[v] = in_a_byte(to[v]);
    }
    place(draw, first, lanes);
}

namespace {
constexpr float kBehind = -1e9f;
}

void Renderer::place(Draw& draw, std::size_t first, std::size_t count) {
    constexpr float kFar = 1e6f;
    const State& state = draw.state;
    const bool placed = state.cull & kNoViewport;
    for (std::size_t n = first; n < first + count; n++) {
        const float* const v = &draw.vertices[n * draw.stride];
        std::array<float, 2>& to = draw.places[n];
        to = {kBehind, kBehind};
        if (!(v[3] > 1e-6f))
            continue;
        const std::array<float, 2> at = placed ? std::array{v[0], v[1]}
                                               : std::array{v[0] / v[3] * state.viewport[1] + state.viewport[0],
                                                            v[1] / v[3] * state.viewport[3] + state.viewport[2]};
        if (std::isfinite(at[0]) && std::isfinite(at[1]))
            to = {std::clamp(at[0], -kFar, kFar), std::clamp(at[1], -kFar, kFar)};
    }
}

namespace {

// Of a triangle that is partly behind the eye, what is before it and in the picture
struct Seen {
    double area = 0;  // twice, and below 0 the other way round
    float left = 0, top = 0, right = 0, bottom = 0;
};

Seen seen_part(const std::array<const float*, 3>& corners, const std::array<float, 6>& viewport, float least_w, float w,
               float h) {
    struct At {
        double x, y, z, w;  // x and y in pixels, times w
    };
    std::array<At, 12> of{};
    std::array<At, 12> left{};
    std::size_t count = 3;
    for (std::size_t n = 0; n < 3; n++) {
        const float* const c = corners[n];
        const std::array<double, 4> v{c[0], c[1], c[2], c[3]};
        of[n] = {v[0] * viewport[1] + v[3] * viewport[0], v[1] * viewport[3] + v[3] * viewport[2], v[2], v[3]};
    }
    const auto cut = [&](auto&& inside) {
        std::size_t kept = 0;
        // Each cut adds one corner at most, but for a sliver whose corners rounding puts on either side in turns.
        const auto keep = [&](const At& at) {
            if (kept < left.size())
                left[kept++] = at;
        };
        for (std::size_t n = 0; n < count; n++) {
            const At& a = of[n];
            const At& b = of[(n + 1) % count];
            const double da = inside(a);
            const double db = inside(b);
            if (da >= 0)
                keep(a);
            if ((da >= 0) != (db >= 0)) {
                const double t = da / (da - db);
                keep({a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, a.w + (b.w - a.w) * t});
            }
        }
        std::swap(of, left);
        count = kept;
    };
    cut([&](const At& a) { return a.w - least_w; });
    cut([](const At& a) { return a.w - a.z; });
    cut([](const At& a) { return a.w + a.z; });
    cut([](const At& a) { return a.x; });
    cut([](const At& a) { return a.y; });
    cut([&](const At& a) { return w * a.w - a.x; });
    cut([&](const At& a) { return h * a.w - a.y; });
    Seen out;
    if (count < 3)
        return out;
    out.left = w;
    out.top = h;
    for (std::size_t n = 0; n < count; n++) {
        const At& a = of[n];
        const At& b = of[(n + 1) % count];
        const double x = a.x / a.w;
        const double y = a.y / a.w;
        out.area += x * (b.y / b.w) - y * (b.x / b.w);
        out.left = std::min(out.left, static_cast<float>(x));
        out.top = std::min(out.top, static_cast<float>(y));
        out.right = std::max(out.right, static_cast<float>(x));
        out.bottom = std::max(out.bottom, static_cast<float>(y));
    }
    return out;
}

}  // namespace

void Renderer::take_memory(Target& target, std::size_t number, const std::vector<InPicture>& shapes,
                           std::vector<Page>& pages) {
    const Draw& draw = target.draws[number];
    target.size.draw(draw.bytes, draw.places.size());
    for (const InPicture& s : shapes) {
        target.size.shape(
            {s.left, s.top, s.right, s.bottom, {&draw.corners[s.corner], draw.ends}, s.several ? &s.at : nullptr},
            [&](unsigned core, unsigned part) {
                pages.push_back({static_cast<std::uint32_t>(number), s.corner / draw.ends, 0,
                                 static_cast<std::uint8_t>(core), static_cast<std::uint8_t>(part)});
            });
    }
}

// A triangle has as much of its area in the picture as the box round it. Only one that is partly behind the eye is
// cut: its corners say nothing about how much of the picture it covers.
void Renderer::measure(const Target& target, Draw& draw, std::vector<InPicture>* shapes) {
    const State& state = draw.state;
    const unsigned width = (target.screen & 0xFFF) + 1;
    const unsigned height = (target.screen >> 12 & 0xFFF) + 1;
    const bool placed = state.cull & kNoViewport;
    const std::uint32_t culled = placed ? 0 : state.cull & 3;
    const std::uint32_t front = state.front;
    const auto w = static_cast<float>(width);
    const auto h = static_cast<float>(height);
    const auto wide = static_cast<float>((front >> kWidthAt) + 1);
    const auto tiles = [](float from, float to) { return std::ceil(to / kTile) - std::floor(from / kTile); };
    draw.seen = 0;
    draw.pixels = draw.tiles = 0;
    // The tiler's tiles are of samples: 16 or 32 pixels
    const unsigned samples = samples_of(target.samples);
    const int across_by = samples == 4 ? 4 : 5;
    const int down_by = samples > 1 ? 4 : 5;
    const auto keep = [&](std::size_t n, int left, int top, int right, int bottom) -> InPicture& {
        return shapes->emplace_back(InPicture{static_cast<std::uint32_t>(n),
                                              static_cast<std::int16_t>(left),
                                              static_cast<std::int16_t>(top),
                                              static_cast<std::int16_t>(right),
                                              static_cast<std::int16_t>(bottom),
                                              false,
                                              {}});
    };
    if (shapes)
        shapes->reserve(draw.corners.size() / draw.ends);
    // There are up to a million shapes a second, and which is the least of three numbers changes from one to the
    // next: so both directions at once, and without branches.
    const auto pair = [](const std::array<float, 2>& of) {
        return _mm_castsi128_ps(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(of.data())));
    };
    const auto extent = [](__m128 from, __m128 to) { return _mm_sub_pd(_mm_cvtps_pd(to), _mm_cvtps_pd(from)); };
    const auto area_of = [](__m128d box) { return _mm_cvtsd_f64(_mm_mul_sd(box, _mm_unpackhi_pd(box, box))); };
    const __m128 behind = _mm_set1_ps(kBehind);
    const __m128 none = _mm_setzero_ps();
    const __m128 size = pair({w, h});
    // The rectangle of tiles keeps pixels out, whole tiles of them. The tiler's memory is taken all the same.
    const std::uint32_t held = state.clip[0] >> 30;
    const auto tile_at = [&](unsigned at, std::uint32_t more) {
        return pair({static_cast<float>(((state.clip[0] >> at & 0xFF) + more) * kTile),
                     static_cast<float>(((state.clip[1] >> at & 0xFF) + more) * kTile)});
    };
    const __m128 held_from = tile_at(16, 0);
    const __m128 held_to = _mm_max_ps(held_from, _mm_min_ps(tile_at(0, 1), size));
    // Of a box in the picture: how much of its area pixels are drawn in
    const auto drawn = [&](__m128 from, __m128 to) {
        const double all = area_of(extent(from, to));
        if (held < 2)
            return held ? 0 : all;
        const __m128 low = _mm_max_ps(from, held_from);
        const double within = area_of(extent(low, _mm_max_ps(low, _mm_min_ps(to, held_to))));
        return held == 2 ? within : all - within;
    };
    const float across_tiles = 1.0f / static_cast<float>(1 << across_by);  // of a pixel
    const float down_tiles = 1.0f / static_cast<float>(1 << down_by);
    const __m128 in_tiles = _mm_setr_ps(across_tiles, down_tiles, across_tiles, down_tiles);
    __m128 least = size;  // of all that is seen
    __m128 most = none;
    for (std::size_t n = 0; n + draw.ends <= draw.corners.size(); n += draw.ends) {
        const auto place = [&](unsigned k) { return pair(draw.places[draw.corners[n + std::min(k, draw.ends - 1)]]); };
        const __m128 a = place(0);
        const __m128 b = place(1);
        const __m128 c = place(2);
        __m128 from = _mm_min_ps(_mm_min_ps(a, b), c);
        __m128 to = _mm_max_ps(_mm_max_ps(a, b), c);
        if (_mm_comieq_ss(from, behind)) {  // nothing else is as small
            if (!_mm_comieq_ss(to, behind) && draw.ends == 3 && !placed) {
                std::array<const float*, 3> corners{};
                bool finite = true;
                for (unsigned k = 0; k < 3; k++) {
                    corners[k] = &draw.vertices[std::size_t{draw.corners[n + k]} * draw.stride];
                    finite =
                        finite && std::all_of(corners[k], corners[k] + 4, [](float v) { return std::isfinite(v); });
                }
                const Seen part =
                    finite ? seen_part(corners, state.viewport,
                                       state.cull & kLeastW && state.least_w > 0 ? state.least_w : 1e-6f, w, h)
                           : Seen{};
                if (!(part.right > part.left && part.bottom > part.top))
                    continue;
                const auto across = tiles(part.left, part.right);
                const auto down = tiles(part.top, part.bottom);
                if (shapes) {
                    keep(n, static_cast<int>(part.left) >> across_by, static_cast<int>(part.top) >> down_by,
                         std::min(static_cast<int>(part.right), static_cast<int>(width - 1)) >> across_by,
                         std::min(static_cast<int>(part.bottom), static_cast<int>(height - 1)) >> down_by);
                }
                if ((culled == 1 && part.area > 0) || (culled == 2 && part.area < 0))
                    continue;
                const __m128 low = pair({part.left, part.top});
                const __m128 high = pair({part.right, part.bottom});
                const double box = area_of(extent(low, high));
                draw.seen++;
                draw.pixels += std::abs(part.area) / 2 * (box > 0 ? drawn(low, high) / box : 1);
                draw.tiles += across == 1 || down == 1 ? across * down : (across * down + across + down) / 2;
                least = _mm_min_ps(least, low);
                most = _mm_max_ps(most, high);
            } else if (!_mm_comieq_ss(to, behind)) {
                draw.seen++;
                draw.pixels += 0.5 * drawn(none, size);
                draw.tiles += 0.5 * tiles(0, w) * tiles(0, h);
                least = none;
                most = size;
                if (shapes)
                    keep(n, 0, 0, static_cast<int>(width - 1) >> across_by, static_cast<int>(height - 1) >> down_by);
            }
            continue;
        }
        const __m128d second = extent(a, b);
        const __m128d third = extent(a, c);
        const __m128d products = _mm_mul_pd(second, _mm_shuffle_pd(third, third, 1));
        const double area = _mm_cvtsd_f64(_mm_sub_sd(products, _mm_unpackhi_pd(products, products)));
        const bool seen = draw.ends != 3 || (area != 0 && (culled != 1 || area <= 0) && (culled != 2 || area >= 0));
        if (!seen && !shapes)
            continue;
        double pixels = std::abs(area) / 2;
        if (draw.ends != 3 || front & kLines) {
            std::array<float, 4> sides{};
            _mm_storeu_ps(sides.data(), _mm_sub_ps(to, from));
            if (draw.ends == 2) {
                pixels = double{std::max(sides[0], sides[1])} * wide;
            } else if (draw.ends == 1) {
                const float given = draw.vertices[std::size_t{draw.corners[n]} * draw.stride + draw.size_at];
                const float point = given > 1.0f ? std::min(given, kMostPoint) : 1.0f;
                from = _mm_sub_ps(from, _mm_set1_ps(point / 2));
                to = _mm_add_ps(to, _mm_set1_ps(point / 2));
                pixels = double{point} * point;
            } else {
                pixels = double{sides[0] + sides[1]} * 1.5 * wide;
            }
        }
        if (_mm_movemask_ps(_mm_or_ps(_mm_cmple_ps(to, none), _mm_cmpge_ps(from, size))) & 3)
            continue;
        // What is in the picture: the pixels from the first one to the one behind the last
        const __m128 in_from = _mm_max_ps(from, none);
        const __m128 in_to = _mm_min_ps(to, size);
        const __m128i last = _mm_cvttps_epi32(in_to);
        const __m128i end = _mm_sub_epi32(last, _mm_castps_si128(_mm_cmplt_ps(_mm_cvtepi32_ps(last), in_to)));
        alignas(16) std::array<int, 4> at{};
        _mm_store_si128(reinterpret_cast<__m128i*>(at.data()), _mm_unpacklo_epi64(_mm_cvttps_epi32(in_from), end));
        // The tiler takes memory for that, whether or not any of it is seen.
        if (shapes) {
            const int left = at[0] >> across_by;
            const int top = at[1] >> down_by;
            const int right = std::max(left, (at[2] - 1) >> across_by);
            const int bottom = std::max(top, (at[3] - 1) >> down_by);
            InPicture& shape = keep(n, left, top, right, bottom);
            if (draw.ends == 3 && right > left && bottom > top) {
                shape.several = true;
                _mm_storeu_ps(shape.at[0].data(), _mm_mul_ps(_mm_movelh_ps(a, b), in_tiles));
                _mm_storel_epi64(reinterpret_cast<__m128i*>(shape.at[2].data()),
                                 _mm_castps_si128(_mm_mul_ps(c, in_tiles)));
            }
        }
        if (!seen)
            continue;
        const double box = area_of(extent(from, to));
        const double inside = drawn(in_from, in_to);
        least = _mm_min_ps(least, in_from);
        most = _mm_max_ps(most, in_to);
        draw.seen++;
        draw.pixels += box > 0 ? pixels * inside / box : pixels;
        constexpr int kWide = kTile;
        const double across = std::max((at[2] + kWide - 1) / kWide - at[0] / kWide, 1);
        const double down = std::max((at[3] + kWide - 1) / kWide - at[1] / kWide, 1);
        draw.tiles += across == 1 || down == 1 ? across * down : (across * down + across + down) / 2;
    }
    const auto tiles_of = [&](__m128 from, __m128 to) {
        std::array<float, 4> box{};
        _mm_storeu_ps(box.data(), _mm_movelh_ps(from, to));
        return box[0] < box[2] && box[1] < box[3] ? double{tiles(box[0], box[2])} * tiles(box[1], box[3]) : 0;
    };
    const double kept = held < 2 ? 0 : tiles_of(_mm_max_ps(least, held_from), _mm_min_ps(most, held_to));
    draw.within = held == 1 || held == 2 ? kept : tiles_of(least, most) - kept;
}

std::vector<Renderer::Page> Renderer::pages(Addr directory, std::uint32_t of) {
    std::vector<Page> pages;
    const auto found = targets_.find({directory, of});
    if (found == targets_.end())
        return pages;
    Target& target = found->second;
    target.size.forget();
    std::vector<InPicture> shapes;
    for (std::size_t n = 0; n < target.draws.size(); n++) {
        shapes.clear();
        measure(target, target.draws[n], &shapes);
        take_memory(target, n, shapes, pages);
    }
    for (Page& page : pages)
        page.clocks = target.draws[page.draw].at(page.shape);
    return pages;
}

Renderer::Shading Renderer::shading(GpuView& memory, const CodeBases& bases, const std::array<std::uint32_t, 3>& words,
                                    const State* of, TextureCache::Later& later, const Picture* own,
                                    const Background* background, bool behind, unsigned samples) {
    Shading out;
    out.uniforms[UsseMachine::kBack] = behind;
    const auto place = [&](unsigned word, std::uint32_t top) {
        return (words[word] & 0x07FF'FFFF) << 4 | (words[1] & top ? 0x8000'0000 : 0);
    };
    const PdsProgram once = run_pds(memory, place(0, 0x4000), words[0] >> 27);
    fill(memory, once, out.uniforms);
    Elsewhere elsewhere;
    out.before = out.uniforms;
    if (once.has_shader)
        run_once(memory, bases, once.shader, out.uniforms, elsewhere, &out.each_tile);

    const PdsProgram fetch = run_pds(memory, place(2, 0x2000), words[2] >> 27);
    if (!fetch.has_shader || !fetch.loads.empty() || !fetch.given.empty())
        throw GpuUnknown("a pixel program that does not start one");
    const ProgramCache::Known read = programs_.get(memory, bases, fetch.shader, false);
    if (read.program->asks_sample && read.program->asks_where)
        throw GpuUnknown("a pixel program that asks for which samples and where it runs");
    out.asks_side = read.program->asks_side;
    out.uniforms[UsseMachine::kSample] = 1;
    if (out.each_tile && (read.program->asks_sample || read.program->asks_where))
        throw GpuUnknown("a program that runs once and asks for the tile, before one that asks where it runs");
    out.before[UsseMachine::kBack] = behind;
    out.before[UsseMachine::kSample] = 1;
    const ProgramCache::Known known =
        out.each_tile ? read : programs_.settled(read, out.uniforms, corner_machines_[0]->machine);
    out.program = known.program;
    out.number = known.number;
    if (read.program->asks_where)
        spread(out.uniforms, elsewhere);
    out.textures = textures_of(memory, *out.program, out.uniforms, elsewhere, &later);
    for (const UsseInstruction& op : out.program->instructions) {
        out.late |=
            op.operation == UsseInstruction::Operation::Kill || op.operation == UsseInstruction::Operation::Depth;
        out.reads_memory |= op.operation == UsseInstruction::Operation::Load;
    }
    for (std::size_t n = 0; out.each_tile && n < out.each_tile->instructions.size(); n++)
        out.reads_memory |= out.each_tile->instructions[n].operation == UsseInstruction::Operation::Load;
    out.writes_memory = out.program->writes;
    if (out.writes_memory && !of)
        throw GpuUnknown("a background whose program writes to memory");

    // Where a vertex has the n-th of its texture coordinates, its colours or its fog. Of coordinates or a colour that
    // it does not have none are given.
    const auto varying = [&](std::uint32_t which, int& at, unsigned& given) {
        const std::uint32_t outputs = of ? of->outputs : 0;
        const std::uint32_t coordinates = of ? of->coordinates : 0;
        int from = 4;
        at = from;
        given = 0;
        const int colour0 = outputs & kColour0 ? 4 : 0;
        const int colour1 = outputs & kColour1 ? 4 : 0;
        if (which == 0xA || which == 0xB) {
            if (!(outputs & (which == 0xA ? kColour0 : kColour1)))
                return;
            at = from + (which == 0xB ? colour0 : 0);
            given = 4;
            return;
        }
        from += colour0 + colour1;
        if (which == 0xC) {
            if (!(outputs & kFog))
                throw GpuUnknown("a fog that no vertex has");
            at = from;
            given = 1;
            return;
        }
        from += outputs & kFog ? kFogRegisters : 0;
        std::uint32_t n = 0;
        for (unsigned c = 0; c < 10; c++) {
            if (const unsigned kind = coordinates >> (3 * c) & 7) {
                if (n++ == which) {
                    given = coordinate_values(kind);
                    at = from;
                    return;
                }
                from += static_cast<int>(coordinate_values(kind));
            }
        }
    };
    for (const PdsInput& input : fetch.inputs) {
        // A background of one colour is given something because it has to be, but does not look at it.
        if (background && !input.textured && !out.program->primaries)
            continue;
        const std::uint32_t it = input.iterator;
        Shading::Input i;
        const bool whole_screen = it == 0xF800 && input.textured;
        if (!whole_screen) {
            // Two bits only say that nothing follows: 25 no value, 11 no texture.
            // Bit 24 asks for what is so anyway: a value over w. Sony's library leaves it off.
            const std::uint32_t value = it >> 12 & 15;
            const std::uint32_t sampled = it & 15;
            const std::uint32_t top = it >> 16;
            const bool iterated = value != 15;
            const bool colour = value == 0xA || value == 0xB;
            // Which corner's value is wanted, 3 for what lies between them. One corner's is there already if the state
            // has it so (kFlatAt).
            const bool flat = colour && of && (top >> 10 & 3) + 1 == (of->cull >> kFlatAt & 3);
            // How the texture's coordinates are taken: 1 as they are, 2 divided by the fourth, 3 as a direction.
            const std::uint32_t taken = it >> 8 & 3;
            // Instead of the first texture coordinates of the vertices the place in a point
            const bool value_in_point = top & 0x4000;
            const bool texel_in_point = it & 0x400;
            // A background's only values: its texture coordinates. Two bits are off that all others have.
            const bool in_picture = background && background->width && background->height && it == kPlaceInPicture;
            if (input.textured != (sampled != 15) || (it & 0xE0) || input.textured != (taken != 0) ||
                (iterated ? (top & (flat ? 0x802E : 0x8C2E)) != (flat ? 0u : 0x0C00u) && !in_picture : top != 0) ||
                (value_in_point && (value || (it >> 22 & 3) > 1)) || (texel_in_point && (sampled || taken != 1)))
                throw GpuUnknown("an interpolation " + hex_number(it));
            out.sprites |= value_in_point || texel_in_point;
            i.value_inside = top & 1;
            i.place_inside = it & 0x10;
            out.inside |= i.value_inside || i.place_inside;
            if (iterated) {
                i.channels = (it >> 22 & 3) + 1;
                const std::uint32_t how = top >> 4 & 0x301;
                if (how == 0x200) {
                    i.format = UsseFormat::F16;
                } else if (how == (colour ? 1u : 0u)) {
                    i.format = UsseFormat::F32;
                } else if (how == 0 && colour) {
                    i.format = UsseFormat::U8;
                } else {
                    throw GpuUnknown("an interpolation " + hex_number(it));
                }
                if (value == 0xD) {
                    if (i.channels > 2 && !of)
                        throw GpuUnknown("the depth of a background for its program");
                    i.value = 0;
                    i.given = 4;
                } else if (value_in_point) {
                    i.value = kInPoint;
                    i.given = 2;
                } else if (in_picture) {
                    i.value = kInPicture;
                    i.given = 2;
                    out.width = background->width;
                    out.height = background->height;
                } else {
                    varying(value, i.value, i.given);
                    if (i.given == 0 && (background || i.channels > 3)) {
                        throw GpuUnknown("values that no vertex has: " + std::to_string(value) +
                                         (background ? " of a background" : ", four of them"));
                    }
                    if (value == 0xC && i.channels > 1)
                        throw GpuUnknown("more than one value of a fog");
                }
                unsigned registers = 1;  // of bytes
                if (i.format == UsseFormat::F32) {
                    registers = i.channels;
                } else if (i.format == UsseFormat::F16) {
                    registers = (i.channels + 1) / 2;
                }
                // Sony's library always names as many registers as there are values. With one for a pixel's place all
                // of its values come too, if it is asked for last and a texture comes with whatever is before it; else
                // colours are lost, how is not known.
                const bool place_last = value == 0xD && input.value_registers == 1 && &input == &fetch.inputs.back() &&
                                        std::all_of(fetch.inputs.begin(), fetch.inputs.end() - 1,
                                                    [](const PdsInput& one) { return one.textured; });
                if (registers != input.value_registers && !place_last) {
                    throw GpuUnknown("an interpolation " + hex_number(it) + " for " +
                                     std::to_string(input.value_registers) + " registers");
                }
            }
            if (input.textured) {
                unsigned given = 2;
                if (texel_in_point) {
                    i.place = kInPoint;
                } else {
                    varying(sampled, i.place, given);
                }
                if (given == 0)
                    throw GpuUnknown("a texture at coordinates that no vertex has: " + std::to_string(sampled));
                i.cube = taken == 3;
                i.divisor = taken == 2 ? 3 : 0;
                if ((taken == 2 && given != 4) || (taken == 3 && given < 3))
                    throw GpuUnknown(std::format("an interpolation 0x{:08x} of {} coordinates", it, given));
            }
        }
        // The usual background: what the target held. Nothing else touches a tile's pixels before
        // it reads them, so they are read from where they lie.
        if (whole_screen && own && !own->halved && input.format == 0 && input.texture_registers) {
            if (const auto lies = plain_pixels(input.texture)) {
                i.own = own->colour.lies_at(lies->at, lies->stride, lies->width, lies->height) &&
                        own->width == lies->width && own->height == lies->height;
            }
        }
        if (i.own) {
            out.own = true;
            i.registers = input.texture_registers;
        } else if (input.textured) {
            i.texture = &textures_.get(memory, input.texture, &later);
            if (input.format == 1)
                throw GpuUnknown("a texture of format 1");
            i.as = static_cast<Texture::As>(input.format);
            i.registers = input.texture_registers;
            // Of what the target held as many as the registers have room for.
            i.share = i.texture->share(i.as, input.partial || whole_screen);
            while (whole_screen && i.as != Texture::As::Stored && i.share.count > 1 &&
                   i.texture->registers(i.as, i.share.count) > i.registers)
                i.share.count--;
            i.coarse = whole_screen && own && own->halved ? 1 : 0;
            if (i.texture->registers(i.as, i.share.count) > i.registers) {
                throw GpuUnknown("a texture of format " + std::to_string(input.format) + " for " +
                                 std::to_string(input.texture_registers) + " registers");
            }
        }
        out.inputs.push_back(i);
    }
    const auto& results = out.program->results;
    out.needs_there = results[0].needs_there || results[1].needs_there;
    std::vector<int> taken;
    for (const Shading::Input& i : out.inputs) {
        for (int c = 0; c < static_cast<int>(i.given) && i.value >= 0; c++)
            taken.push_back(i.value + c);
        for (int c = 0; c < (i.cube ? 3 : 2) && i.texture && i.place >= 0; c++)
            taken.push_back(i.place + c);
        if (i.texture && i.place >= 0 && i.divisor)
            taken.push_back(i.place + static_cast<int>(i.divisor));
    }
    std::ranges::sort(taken);
    out.asks_again = std::ranges::adjacent_find(taken) != taken.end();
    out.plain = out.inputs.empty() && out.program->direct && out.program->steps.empty() &&
                (results[0].same || results[0].untouched) && (results[1].same || results[1].untouched);
    const UsseMachine& machine = corner_machines_[0]->machine;
    out.as_it_was = out.own && out.inputs.size() == 1 && out.program->direct && out.program->steps.empty() &&
                    !results[0].same && !results[0].untouched &&
                    machine.result(*out.program, 0) == machine.primary[0].data();
    if (out.each_tile)
        out.plain = out.as_it_was = false;
    if (!elsewhere.empty()) {
        out.plain = out.as_it_was = false;
        out.pipes.push_back({out.program, out.uniforms});
        for (const UsseMachine::Uniforms& there : elsewhere) {
            const auto& on =
                out.pipes.emplace_back(programs_.settled(read, there, corner_machines_[0]->machine).program, there);
            out.needs_there |= on.program->results[0].needs_there || on.program->results[1].needs_there;
        }
    }
    if (own)
        samples = own->samples;
    if (read.program->asks_sample && samples > 1) {
        out.plain = out.as_it_was = false;
        out.per_sample.resize(std::size_t{1} << samples);
        for (std::uint32_t these = 1; these < out.per_sample.size(); these++) {
            if (own && !std::has_single_bit(these))
                continue;
            UsseMachine::Uniforms there = out.uniforms;
            there[UsseMachine::kSample] = these;
            const auto& on =
                out.per_sample[these] = {programs_.settled(read, there, corner_machines_[0]->machine).program, there};
            out.needs_there |= on.program->results[0].needs_there || on.program->results[1].needs_there;
        }
    }
    return out;
}

void Renderer::set_up(const Draw& draw, unsigned number, const Picture& picture, Portion& portion) {
    // What lies behind the eye or far outside is cut off before the corners get their places.
    const State& state = draw.state;
    const unsigned stride = draw.stride;
    const auto& vp = state.viewport;
    std::vector<float>& places = portion.corners;  // where all the corners are that there have been
    std::vector<std::size_t>& corners = portion.corners_left;
    places.resize(std::size_t{stride} * draw.ends);
    const bool placed = state.cull & kNoViewport;
    for (unsigned n = 0; n < draw.ends; n++) {
        const float* const v = &draw.vertices[std::size_t{draw.corners[draw.ends * number + n]} * stride];
        std::copy_n(v, stride, &places[std::size_t{n} * stride]);
        // On the screen already: not divided by w, which is what the values are to be multiplied by
        if (placed && (!(v[3] > 0) || !(v[0] >= -1024 && v[0] <= 7167 && v[1] >= -1024 && v[1] <= 7167)))
            throw GpuUnknown("a vertex on the screen already, outside the guard band or with a w that is not above 0");
        for (unsigned k = 0; k < 4; k++) {
            if (!std::isfinite(v[k]))
                return;
        }
    }
    const unsigned colours_end = end_of_colours(state.outputs);
    if (const unsigned of = state.cull >> kFlatAt & 3; of && draw.ends == 3) {
        for (unsigned n = 0; n < 3; n++) {
            std::copy_n(&places[std::size_t{of - 1} * stride + 4], colours_end - 4,
                        &places[std::size_t{n} * stride + 4]);
        }
    }
    const float least = state.cull & kLeastW && state.least_w > 0 ? state.least_w : 1e-6f;
    // A new corner is worked out from the two of the triangle's own that its side runs between, also if
    // that was cut before, and rounded once: so two triangles have the same one on a side they share.
    const auto cut_if = [&](auto&& inside) {
        if (std::none_of(corners.begin(), corners.end(), [&](std::size_t c) { return inside(&places[c]) < 0; }))
            return;
        std::vector<std::size_t>& left = portion.corners_kept;
        left.clear();
        for (std::size_t n = 0; n < corners.size(); n++) {
            const std::size_t a = corners[n];
            const std::size_t b = corners[(n + 1) % corners.size()];
            const float da = inside(&places[a]);
            const float db = inside(&places[b]);
            if (da >= 0)
                left.push_back(a);
            if ((da >= 0) != (db >= 0) && (corners.size() > 2 || !n)) {  // a line does not come back
                const std::size_t c = places.size();
                left.push_back(c);
                places.resize(c + stride);
                const std::uint8_t side = portion.sides_of[a / stride] & portion.sides_of[b / stride];
                portion.sides_of.push_back(side);
                std::size_t from = a;
                std::size_t to = b;
                double df = da;
                double dt = db;
                if (std::has_single_bit(side)) {
                    const unsigned across = std::countr_zero(side);
                    const std::size_t p = (across + 1) % 3 * stride;
                    const std::size_t q = (across + 2) % 3 * stride;
                    const float dp = inside(&places[p]);
                    const float dq = inside(&places[q]);
                    if ((dp >= 0) != (dq >= 0)) {
                        from = p;
                        to = q;
                        df = dp;
                        dt = dq;
                    }
                }
                for (unsigned k = 0; k < stride; k++)
                    places[c + k] = static_cast<float>((places[to + k] * df - places[from + k] * dt) / (df - dt));
                for (unsigned k = 4; k < colours_end; k++)
                    places[c + k] = in_a_byte(places[c + k]);
            }
        }
        corners.swap(left);
    };
    // What is left of the shape between these of the vertices. Of a triangle it is drawn as a fan round the corner that
    // comes last when it is gone round from its first vertex on. The order of those is that of y by size, before the
    // division by w; of two alike the one above 0 is first, then the one with the lesser x by size.
    const auto cut = [&](std::initializer_list<unsigned> vertices) {
        corners.clear();
        for (const unsigned n : vertices)
            corners.push_back(std::size_t{n} * stride);
        if (placed)  // without the viewport nothing is clipped
            return;
        places.resize(std::size_t{stride} * draw.ends);
        portion.sides_of.assign({6, 5, 3});
        portion.sides_of.resize(draw.ends);
        const auto key = [&](std::size_t c) {
            return std::tuple(std::abs(places[c + 1]), places[c + 1] < 0, std::abs(places[c]), places[c] < 0);
        };
        if (corners.size() == 3) {
            std::ranges::stable_sort(corners, [&](std::size_t a, std::size_t b) { return key(a) < key(b); });
        }
        const bool turned = corners.size() == 3 &&
                            (corners[1] + 2 * std::size_t{stride} - corners[0]) % (3 * std::size_t{stride}) == stride;
        cut_if([&](const float* c) { return c[3] - c[2]; });
        cut_if([&](const float* c) { return c[3] + c[2]; });
        cut_if([&](const float* c) { return c[3] - least; });
        for (unsigned n = 0; n < draw.planes; n++)
            cut_if([&](const float* c) { return c[draw.planes_at + n]; });
        if (corners.size() == 3 && places.size() == std::size_t{3} * stride) {  // nothing was cut off
            corners.assign({0, stride, std::size_t{2} * stride});
        } else if (corners.size() > 2) {
            std::ranges::rotate(corners, corners.end() - 1);
            if (turned)
                std::reverse(corners.begin() + 1, corners.end());
        }
        for (unsigned axis = 0; axis < 2; axis++) {
            for (const float edge : {kGuard, -kGuard}) {
                cut_if([&](const float* c) {
                    return std::copysign(1.0f, edge) * (c[axis] * vp[2 * axis + 1] + c[3] * vp[2 * axis]) +
                           kGuard * c[3];
                });
            }
        }
    };

    // Where the viewport puts a corner, and its depth: times 1 / w, which is a float, then the
    // rest in one go
    struct Corner {
        const float* at;
        float over;  // 1 / w
        const float& operator[](unsigned n) const { return at[n]; }
    };
    const auto corner_at = [&](const float* c) { return Corner{c, placed ? c[3] : one_over_w(c[3])}; };
    const bool by_w = state.cull & kDepthByW;
    const auto place_of = [&](const Corner& c, unsigned axis) {
        if (axis == 2 && by_w && !placed)
            return static_cast<float>(static_cast<double>(c.over) * vp[5] + vp[4]);
        return placed ? c[axis]
                      : static_cast<float>(static_cast<double>(c[axis]) * c.over * vp[2 * axis + 1] + vp[2 * axis]);
    };
    const auto snapped = [](float at) { return static_cast<int>(std::floor(at * kFine + 0.5f)); };
    const auto on_screen = [&](const Corner& c, unsigned axis) { return snapped(place_of(c, axis)); };
    struct Face {
        std::uint32_t front, bias, stencil;
    };
    const Face front{state.front, state.bias, state.stencil};
    const Face back{state.back[0], state.back[1], state.back[2]};
    // Three corners and where on the screen they are, not on one line
    struct Three {
        std::array<Corner, 3> c;
        std::array<int, 3> x, y;
    };
    bool behind = false;  // whether what follows is seen from there
    // A shape that has the words of this face, its values from three corners and its depth from
    // three
    const auto shape_of = [&](const Face& face, const Three& corner, const Three& deep) {
        const auto& [c, x, y] = corner;
        Triangle t{};
        t.front = face.front;
        t.stencil = face.stencil;
        t.index = face.bias & 0xFFF;
        t.behind = behind;
        t.between = Between(x, y);
        // A bias: so many of the least steps of each corner's own depth, and so much of the slopes.
        const auto signed_five = [](std::uint32_t v) {
            return static_cast<int>(v & 31) - static_cast<int>(v & 16) * 2;
        };
        const int units = signed_five(face.bias >> 16);
        const int slopes = signed_five(face.bias >> 21);
        double z[3];
        for (unsigned n = 0; n < 3; n++) {
            t.w[n] = c[n].over;
            z[n] = place_of(deep.c[n], 2);
            if (units) {
                z[n] += units *
                        static_cast<double>(std::bit_cast<float>(
                            std::bit_cast<std::uint32_t>(static_cast<float>(z[n])) & 0x7F80'0000)) /
                        (1 << 23);
            }
            z[n] = std::max(z[n], 0.0);
        }
        t.depth = DepthPlane(Between(deep.x, deep.y), z);
        if (slopes)
            t.depth.start += slopes * (std::abs(t.depth.across) + std::abs(t.depth.down));
        int up = 0;
        t.flat = c[0][3] == c[1][3] && c[0][3] == c[2][3] && std::frexp(c[0][3], &up) == 0.5f;
        t.values_at = portion.values.size();
        t.held = draw.values * 3 + (draw.sprites ? 6 : 0);
        portion.values.resize(t.values_at + t.held);
        float* const values = portion.values.data() + t.values_at;
        for (unsigned k = 4; k < 4 + draw.values; k++) {
            for (unsigned n = 0; n < 3; n++)
                values[(k - 4) * 3 + n] = t.flat ? c[n][k] : c[n][k] * t.w[n];
        }
        return t;
    };
    // A triangle, whose corners run with the clock. The values may be those of another one.
    const auto fill = [&](const Face& face, const Three& corner, const Three* values) {
        Triangle t = shape_of(face, values ? *values : corner, corner);
        const auto& [c, x, y] = corner;
        for (unsigned n = 0; n < 3; n++) {
            t.x[n] = x[n];
            t.y[n] = y[n];
        }
        // (not with a list: for three values the library's vector code takes far longer)
        // NOLINTBEGIN(modernize-min-max-use-initializer-list)
        t.left = std::max(std::min(std::min(x[0], x[1]), x[2]) >> 4, 0);
        t.top = std::max(std::min(std::min(y[0], y[1]), y[2]) >> 4, 0);
        t.right = std::max(std::max(x[0], x[1]), x[2]) >> 4;
        t.bottom = std::max(std::max(y[0], y[1]), y[2]) >> 4;
        // NOLINTEND(modernize-min-max-use-initializer-list)
        portion.triangles.push_back(t);
    };
    // A line: across the longer of its ways so many pixels as it is wide, with the same values.
    const auto line = [&](const Face& face, const Corner& from, const Corner& to, const Three* values) {
        const std::array<int, 2> a{on_screen(from, 0), on_screen(from, 1)};
        const std::array<int, 2> b{on_screen(to, 0), on_screen(to, 1)};
        if (a == b)
            return;
        const unsigned along = std::abs(b[0] - a[0]) >= std::abs(b[1] - a[1]) ? 0 : 1;
        const unsigned across = 1 - along;
        const bool fills = face.front & kLastPixel;
        const bool up = b[along] > a[along];
        const int way = up ? 1 : -1;
        // Whether an end is in the diamond round the middle of a pixel, its corners with it:
        // of the pixel whose middle is at the end or was passed last, or is the next to be
        const auto in = [&](const std::array<int, 2>& end, bool next) {
            const int n = up == next ? (end[along] + kFine / 2 - 1) >> 4 : (end[along] - kFine / 2) >> 4;
            const int e = end[along] - n * kFine - kFine / 2;
            const int c = (end[across] & (kFine - 1)) - kFine / 2;
            return std::abs(e) + std::abs(c) < kFine / 2 || (std::abs(e) == kFine / 2 && !c) || !e;
        };
        // It is drawn from the pixel in whose diamond it begins up to that in whose diamond it
        // ends, which is left out unless the state says otherwise. For that its ends are half a
        // pixel further back or on, and then it has the pixels whose middle it passes, with one
        // at its lower end but not one at its upper.
        std::array<int, 2> begin = a;
        std::array<int, 2> end = b;
        const std::int64_t length = std::abs(b[along] - a[along]);
        const std::int64_t rise = std::int64_t{b[across] - a[across]} * kFine / 2;
        const auto move = [&](std::array<int, 2>& place, int sign) {
            const std::int64_t twice = 2 * sign * rise + length;
            const std::int64_t whole = twice / (2 * length);  // the nearest step
            place[along] += sign * way * kFine / 2;
            place[across] += static_cast<int>(whole - (twice < whole * 2 * length));
        };
        if (in(a, false))
            move(begin, -1);
        if (in(b, fills))
            move(end, fills ? 1 : -1);
        // The values are those of the ends, and of a place beside the first with the same. The
        // depth is the same way between the moved ones.
        Three own{{from, to, from}, {a[0], b[0], a[0]}, {a[1], b[1], a[1]}};
        Three deep{own.c, {begin[0], end[0], begin[0]}, {begin[1], end[1], begin[1]}};
        (along ? own.x : own.y)[2] += kFine;
        (along ? deep.x : deep.y)[2] += kFine;
        Triangle t = shape_of(face, values ? *values : own, deep);
        t.kind = along ? Triangle::Standing : Triangle::Lying;
        // Its two sides, with the clock: the upper one to the right, or the right one down
        const std::array<int, 2>& low = up ? begin : end;
        const std::array<int, 2>& high = up ? end : begin;
        const int half = static_cast<int>((face.front >> kWidthAt) + 1) * (kFine / 2);
        const int side = along ? half : -half;
        (along ? t.y : t.x)[0] = low[along];
        (along ? t.y : t.x)[1] = high[along];
        (along ? t.y : t.x)[2] = low[along];
        (along ? t.x : t.y)[0] = low[across] + side;
        (along ? t.x : t.y)[1] = high[across] + side;
        (along ? t.x : t.y)[2] = low[across] - side;
        bool any = false;
        for (unsigned k = 0; k < picture.samples; k++) {
            const auto [first, last] = t.ends((along ? picture.sample_y : picture.sample_x)[k]);
            any |= first <= last;
        }
        if (!any)
            return;
        (along ? t.top : t.left) = std::max(low[along] >> 4, 0);
        (along ? t.bottom : t.right) = high[along] >> 4;
        (along ? t.left : t.top) = std::max((std::min(low[across], high[across]) - half) >> 4, 0);
        (along ? t.right : t.bottom) = (std::max(low[across], high[across]) + half) >> 4;
        portion.triangles.push_back(t);
    };
    // A square round a corner
    const auto point = [&](const Face& face, const Corner& c, float size, const Three* values) {
        const float x = place_of(c, 0);
        const float y = place_of(c, 1);
        const int left = snapped(x - size / 2);
        const int right = snapped(x + size / 2);
        const int top = snapped(y - size / 2);
        const int bottom = snapped(y + size / 2);
        if (left >= right || top >= bottom)
            return;
        fill(face, {{c, c, c}, {left, right, left}, {top, top, bottom}}, values);
        fill(face, {{c, c, c}, {right, right, left}, {top, bottom, bottom}}, values);
        const std::uint32_t mode = face.front & kLines;
        for (std::size_t k = portion.triangles.size() - 2; k < portion.triangles.size() && draw.sprites; k++) {
            // From 0 at the left to 1 at the right side, and from 0 at the upper one to 1 or back.
            // At a triangle's corner it is 0, or no number if that has no area.
            const Triangle& t = portion.triangles[k];
            float* const place = portion.values.data() + t.values_at + t.held - 6;
            for (unsigned n = 0; n < 3; n++) {
                place[n] = (mode == kPlaceUp || mode == kPlaceDown) && t.x[n] == right ? 1.0f : 0.0f;
                place[n + 3] =
                    (mode == kPlaceUp && t.y[n] == top) || (mode == kPlaceDown && t.y[n] == bottom) ? 1.0f : 0.0f;
            }
        }
    };

    if (draw.ends < 3) {  // lines and points are always seen from the front
        if (draw.ends == 2) {
            cut({0, 1});
        } else {
            cut({0});
        }
        if (corners.size() != draw.ends)
            return;
        if (draw.ends == 2) {
            line(front, corner_at(&places[corners[0]]), corner_at(&places[corners[1]]), nullptr);
            return;
        }
        const float size = places[corners[0] + draw.size_at];
        if (std::isnan(size))
            throw GpuUnknown("a point whose width is not a number");
        point(front, corner_at(&places[corners[0]]), std::clamp(size, 1.0f, kMostPoint), nullptr);
        return;
    }
    cut({0, 1, 2});
    for (std::size_t fan = 1; fan + 1 < corners.size(); fan++) {
        const Corner a = corner_at(&places[corners[0]]);
        const Corner b = corner_at(&places[corners[fan]]);
        const Corner c = corner_at(&places[corners[fan + 1]]);
        const std::array<int, 3> x{on_screen(a, 0), on_screen(b, 0), on_screen(c, 0)};
        const std::array<int, 3> y{on_screen(a, 1), on_screen(b, 1), on_screen(c, 1)};
        const std::int64_t area = std::int64_t{x[1] - x[0]} * (y[2] - y[0]) - std::int64_t{x[2] - x[0]} * (y[1] - y[0]);
        // Front faces are the ones that run with the clock on the screen. Whatever way they are drawn
        // one side is culled, but none where the vertices are on the screen already.
        const std::uint32_t culled = placed ? 0 : state.cull & 3;
        if ((culled == 1 && area > 0) || (culled == 2 && area < 0))
            continue;
        behind = area < 0;
        const Face& face = (state.front & kTwoSided) && behind ? back : front;
        if (const std::uint32_t mode = face.front & kLines) {
            // Its sides or its corners, in the way they go round, with the values that the triangle
            // has there. One without an area goes with the sides that are culled, also if none are. Where nothing
            // is culled, it has them too if its corners are three; its values are none.
            if (!placed && area == 0)
                continue;
            const auto same = [&](unsigned m, unsigned n) { return x[m] == x[n] && y[m] == y[n]; };
            if (same(0, 1) || same(1, 2) || same(2, 0))
                continue;
            std::vector<float>& held = portion.values_from;
            held.assign(a.at, a.at + stride);
            held.insert(held.end(), b.at, b.at + stride);
            held.insert(held.end(), c.at, c.at + stride);
            const unsigned sides = draw.sides.empty() ? 7 : draw.sides[number];
            const Three values{{Corner{held.data(), a.over}, Corner{&held[stride], b.over},
                                Corner{&held[std::size_t{2} * stride], c.over}},
                               x,
                               y};
            for (unsigned n = 0; n < 3; n++) {
                if (!(sides >> n & 1))
                    continue;
                if (mode == kSidesAsLines) {
                    cut({n, (n + 1) % 3});
                } else {
                    cut({n});
                }
                if (mode == kSidesAsLines && corners.size() == 2) {
                    line(face, corner_at(&places[corners[0]]), corner_at(&places[corners[1]]), &values);
                } else if (mode == kCornersAsPoints && corners.size() == 1) {
                    point(face, corner_at(&places[corners[0]]), static_cast<float>((face.front >> kWidthAt) + 1),
                          &values);
                }
            }
            return;
        }
        if (area > 0) {
            fill(face, {{a, b, c}, x, y}, nullptr);
        } else if (area < 0) {
            fill(face, {{a, c, b}, {x[0], x[2], x[1]}, {y[0], y[2], y[1]}}, nullptr);
        }
    }
}

GpuWork Renderer::scene(Addr directory, const Command& command, const CodeBases& bases) {
    const std::uint32_t size = command[kBackground + 3];  // each and 1024, the second in sixteenths
    return scene(directory, command[kTarget],
                 {{command[kBackground], command[kBackground + 1], command[kBackground + 2]},
                  (size >> 20) - 1024,
                  (size >> 4 & 0xFFFF) - 1024},
                 GpuView(bus_, directory).words<64>(command[kDetails]), bases);
}

GpuWork Renderer::scene(Addr directory, std::uint32_t of, const Background& background, const Details& details,
                        const CodeBases& bases, const Part* part) {
    const auto found = targets_.find({directory, of});
    if (found == targets_.end())
        throw GpuUnknown("a picture without any geometry");
    Target& target = found->second;
    GpuView memory(bus_, directory);
    textures_.next_scene();
    programs_.next_scene();
    for (unsigned n = 0; n < 2; n++) {
        const unsigned at = kConversions + 4 * n;
        textures_.conversions[n] = {details[at],
                                    details[at + 1],
                                    details[at + 2],
                                    details[at + 3],
                                    details[kConversions + 8 + n],
                                    details[kConversions + 10 + n]};
    }
    for (const auto& word : kAlways) {
        if ((details[word.at] & ~word.loose) != word.value)
            throw GpuUnknown("details with " + hex_number(details[word.at]) + " in word " + std::to_string(word.at));
    }
    // The tiler's samples are the picture's.
    if (details[36] != target.places || details[8] != samples_of(target.samples) / 2u)
        throw GpuUnknown("details with samples " + hex_number(details[36]) + " and " + hex_number(details[8]));
    auto job = std::make_unique<Job>();
    job->later.picture = handed_ + 1;
    {
        const std::lock_guard lock(mutex_);
        job->later.drawn = finished_;
    }
    Picture& picture = job->picture;
    picture.width = (target.screen & 0xFFF) + 1;
    picture.height = (target.screen >> 12 & 0xFFF) + 1;
    picture.depth = std::bit_cast<float>(details[kDepthStart]);
    picture.stencil = details[kStencilStart] & 0xFF;
    picture.mask = details[kStencilStart] & kMaskStart;
    picture.directory = directory;
    picture.samples = samples_of(target.samples);
    for (unsigned n = 0; n < picture.samples; n++) {  // the places of others that the word may have count for nothing
        picture.sample_x[n] = static_cast<int>(target.places >> (8 * n) & 15);
        picture.sample_y[n] = static_cast<int>(target.places >> (8 * n + 4) & 15);
    }

    // The program at the end of a tile gives six words to what writes it to memory.
    {
        if (!details[kTileData])
            throw GpuUnknown("a picture without a program for the end of a tile");
        std::uint32_t at =
            usse_address(bases, asking(kAsksConstants, [&] { return memory.word(details[kTileProgram]); }));
        const auto instruction = [&](std::uint32_t from) {
            return asking(kAsksCode, [&] { return memory.words<2>(from); });
        };
        std::array<std::uint32_t, 6> surface{};
        if (instruction(at) != std::array<std::uint32_t, 2>{0, 0xFA44'0700})
            throw GpuUnknown("a program for the end of a tile");
        for (std::uint32_t n = 0; n < 6; n++) {
            const auto [low, high] = instruction(at += 8);
            if ((high & 0xFFFC'0E0F) != 0xFCA0'0000 || low >> 21 != n)
                throw GpuUnknown("an instruction for the end of a tile: " + hex_number(high) + " " + hex_number(low));
            surface[n] = (low & 0x1F'FFFF) | (high >> 4 & 31) << 21 | (high >> 12 & 63) << 26;
        }
        // The last one says how: the mean of the samples or all of them, dithered, with gamma.
        const auto [low, high] = instruction(at + 8);
        const std::uint32_t gamma = high >> 22 & 3;
        const bool mean = low & 0x0040'0000;
        const bool dither = low & 0x0200'0000;
        if ((low & ~0x0240'0000u) != 0x0120'0082 || (high & ~0x00C0'0000u) != 0xFB24'0000 || gamma == 2)
            throw GpuUnknown("how the program for the end of a tile ends: " + hex_number(high) + " " + hex_number(low));
        picture.every = picture.samples > 1 && !mean;
        picture.halved = picture.samples == 1 && mean;
        if (picture.halved && ((picture.width | picture.height) & 1))
            throw GpuUnknown("the mean of 2 x 2 pixels of a picture with an odd size");
        if (picture.halved &&
            std::any_of(&details[kFilter], &details[kFilter] + 9, [](std::uint32_t word) { return word; }))
            throw GpuUnknown("a picture that is made smaller by a filter of its own");
        const unsigned fine_x = picture.every ? picture.fine_x() : 1;
        const unsigned fine_y = picture.every ? picture.fine_y() : 1;
        ColourPacking::Gamma curves = ColourPacking::Gamma::None;
        if (gamma)
            curves = gamma == 1 ? ColourPacking::Gamma::First : ColourPacking::Gamma::Both;
        asking(kAsksColours, [&] {
            picture.colour.set_up(memory, surface, curves, dither, picture.width * fine_x / (picture.halved ? 2 : 1),
                                  picture.height * fine_y / (picture.halved ? 2 : 1));
        });
        picture.words = picture.colour.registers();
        if (mean && picture.colour.written() && picture.colour.channels() == Channels::Floats)
            throw GpuUnknown("the mean of samples of a picture of format " + hex_number(surface[0]));
    }

    if ((details[kDepthControl] & kDepthKept) && details[kDepthBase])
        throw GpuUnknown("a depth surface from " + hex_number(details[kDepthBase]));
    asking(kAsksDepths, [&] {
        picture.surface.set_up(memory, details[kDepthControl],
                               {details[kDepthAt], details[kDepthAt + 1], details[kDepthAt + 2], details[kDepthAt + 3]},
                               picture.width * picture.fine_x(), picture.height * picture.fine_y(),
                               target.depths != nullptr, part && part->keeps);
    });
    picture.every_tile = details[kTiles] & kEveryTile;
    if (picture.surface.loads())
        picture.depths_before = target.depths;
    if (part && part->keeps && picture.surface.stores()) {
        target.depths = target.depths ? std::make_shared<DepthParts>(*target.depths)
                                      : std::make_shared<DepthParts>(picture.depth_parts());
        picture.depths_after = target.depths;
    }
    picture.masked = !picture.mask || picture.surface.keeps_mask();

    picture.background = shading(memory, bases, background.state, nullptr, job->later, &picture, &background);
    // What the triangles need of the memory. The triangles themselves are set up by whoever
    // draws the picture, so it is not known yet which of a draw's sides are seen.
    job->draws = part ? first_draws(target, *part) : std::move(target.draws);
    job->shaded.resize(job->draws.size());
    picture.shadings.reserve(2 * job->draws.size());
    PictureTime time;
    std::unordered_set<const Texture*> near;
    job->none.shades = false;
    for (std::size_t n = 0; n < job->draws.size(); n++) {
        const Draw& draw = job->draws[n];
        const State& state = draw.state;
        if (state.clip[0] >> 30 == 1 || draw.corners.empty())
            continue;
        bool shades = false;
        const auto side = [&](std::uint32_t front, std::uint32_t bias) {
            shades |= (front >> 25 & 7) != kMaskUpdate && !(front & kNoShader);
            if (!(front & kVisibility))
                return;
            if (job->counts.empty()) {
                job->counts = std::vector<std::atomic<std::uint32_t>>(kCounters * UsseMachine::kCores);
                picture.counts = job->counts.data();
            }
            const std::uint32_t number = counter_of(front, bias);
            job->counters.try_emplace(number, Job::Counter{number});
        };
        side(state.front, state.bias);
        if (state.front & kTwoSided)
            side(state.back[0], state.back[1]);
        if (!shades)
            continue;
        try {
            job->shaded[n].shading = &picture.shadings.emplace_back(
                shading(memory, bases, state.shader, &state, job->later, nullptr, nullptr, false, picture.samples));
            if (job->shaded[n].shading->asks_side) {
                job->shaded[n].behind = &picture.shadings.emplace_back(
                    shading(memory, bases, state.shader, &state, job->later, nullptr, nullptr, true, picture.samples));
            }
            picture.asks_samples |= !job->shaded[n].shading->per_sample.empty();
            picture.reads_memory |= job->shaded[n].shading->reads_memory;
            picture.writes_memory |= job->shaded[n].shading->writes_memory;
            for (const Shading* const one : {job->shaded[n].shading, job->shaded[n].behind})
                picture.tallied |= one && one->program->branches;
            job->draws[n].sprites = job->shaded[n].shading->sprites;
            const auto points = [&](std::uint32_t mode) {
                return draw.ends == 1 || (draw.ends == 3 && (mode & kLines) == kCornersAsPoints);
            };
            if (draw.sprites && !(points(state.front) && (!(state.front & kTwoSided) || points(state.back[0]))))
                throw GpuUnknown("a place in a point for what is none");
        } catch (...) {
            job->shaded[n].failure = std::current_exception();
        }
    }
    // Each core has a table for what is visible in its tiles.
    for (auto& [number, counter] : job->counters) {
        for (unsigned core = 0; core < UsseMachine::kCores; core++) {
            counter.address[core] = details[kVisibilityAt + core] + 4 * number;
            try {
                counter.at[core] = memory.page(counter.address[core]) + counter.address[core] % GpuView::kPage;
            } catch (const GpuFault&) {
                counter.at[core] = nullptr;  // which only matters if there is something to write
            }
        }
    }
    if (!part)
        targets_.erase(found);
    // What a program that branches does is known when it has run. One that reads or writes memory runs here anyway.
    picture.tallied |= picture.reads_memory || picture.writes_memory;
    for (Shading& one : picture.shadings) {
        if (picture.tallied)
            one.tally = std::make_unique<Tally>();
    }
    const auto add_up = [&](const Job& all) {
        for (std::size_t n = 0; n < all.draws.size(); n++) {
            const bool opaque = (all.draws[n].state.front >> 25 & 7) == 0;
            const Job::Shaded& shaded = all.shaded[n];
            if (!shaded.shading || shaded.failure)
                continue;
            time.draw(shaded.shading->time(all.draws[n], opaque, near, shaded.shading->tally.get()));
            if (shaded.behind && shaded.behind->tally && shaded.behind->tally->lanes) {
                PictureTime::Draw behind = shaded.behind->time(all.draws[n], opaque, near, shaded.behind->tally.get());
                behind.shapes = 0;  // they are in the other one
                behind.tiles = 0;
                time.draw(behind);
            }
        }
    };
    const auto in_main = [&](std::uint32_t at) { return memory.in_main(at); };
    const auto own = picture.surface.moved(false, in_main);
    const auto elsewhere = picture.surface.moved(true, in_main);
    const bool colour = picture.colour.written() && in_main(picture.colour.at());
    const unsigned colours = picture.every ? picture.samples : 1;
    PictureTime::Picture whole{
        .width = picture.width,
        .height = picture.height,
        .samples = picture.samples,
        .wide = picture.words > 1,
        .loads = picture.samples * own[0],
        .stores = picture.samples * own[1],
        .main = picture.samples * (elsewhere[0] + elsewhere[1]) + (colour ? colours * picture.colour.bytes() : 0),
        .shop = shop_};
    if (!picture.tallied)
        add_up(*job);
    const bool tallied = picture.tallied;
    if (tallied)
        picture.work.assign(picture.tiles(), 0);
    hand_over(job);
    if (tallied) {
        add_up(*job);
        whole.uneven = busiest_core(picture.work, (picture.width + kTile - 1) / kTile);
    }
    const GpuWork work = time.work(whole, mhz_);
    if (part)  // the next one has to know what this one leaves
        finish();
    return work;
}

std::vector<Renderer::Draw> Renderer::first_draws(Target& target, const Part& part) {
    std::vector<Draw>& all = target.draws;
    const std::size_t whole = std::min<std::size_t>(part.draw, all.size());
    std::vector<Draw> first(std::make_move_iterator(all.begin()),
                            std::make_move_iterator(all.begin() + static_cast<std::ptrdiff_t>(whole)));
    all.erase(all.begin(), all.begin() + static_cast<std::ptrdiff_t>(whole));
    if (all.empty() || !part.shape)
        return first;
    // One of them is divided: both have all of its vertices.
    Draw& rest = all.front();
    const auto cut =
        static_cast<std::ptrdiff_t>(std::min<std::size_t>(std::size_t{part.shape} * rest.ends, rest.corners.size()));
    Draw begun = rest;
    begun.ended = rest.began = rest.at(part.shape);
    begun.corners.erase(begun.corners.begin() + cut, begun.corners.end());
    rest.corners.erase(rest.corners.begin(), rest.corners.begin() + cut);
    if (const auto marks = std::min<std::ptrdiff_t>(part.shape, std::ssize(rest.sides)); marks) {
        begun.sides.erase(begun.sides.begin() + marks, begun.sides.end());
        rest.sides.erase(rest.sides.begin(), rest.sides.begin() + marks);
    }
    measure(target, target.draws[0], nullptr);
    std::swap(all.front(), begun);
    measure(target, target.draws[0], nullptr);
    std::swap(all.front(), begun);
    first.push_back(std::move(begun));
    return first;
}

void Renderer::prepare(Job& job, Hand& hand) {
    Picture& picture = job.picture;
    const auto shapes_of = [](const Draw& draw) {
        // The rectangle of tiles: not looked at, nothing is drawn at all, nothing outside of it, or nothing inside
        return draw.state.clip[0] >> 30 == 1 ? 0 : draw.corners.size() / draw.ends;
    };
    std::size_t shapes = 0;
    for (const Draw& draw : job.draws)
        shapes += shapes_of(draw);
    constexpr std::size_t kLeast = 256;  // fewer are not worth another thread
    const std::size_t count = std::clamp<std::size_t>(shapes / kLeast, 1, std::size_t{hand.workers.count()} * 3);
    if (hand.portions.size() < count)
        hand.portions.resize(count);
    std::size_t draw = 0;
    std::size_t first = 0;
    for (std::size_t n = 0; n < count; n++) {
        while (draw < job.draws.size() && first >= shapes_of(job.draws[draw]))
            first -= shapes_of(job.draws[draw++]);
        hand.portions[n].draw = draw;
        hand.portions[n].first = static_cast<unsigned>(first);
        hand.portions[n].shapes = shapes * (n + 1) / count - shapes * n / count;
        first += hand.portions[n].shapes;
    }
    if (count == 1) {
        prepare(job, hand.portions[0]);
    } else {
        hand.workers.run(count, [&](unsigned, std::size_t n) { prepare(job, hand.portions[n]); });
    }
    picture.portions = {hand.portions.data(), count};
    for (const Portion& portion : picture.portions) {
        picture.masked |= portion.masked;
        for (const auto& [counter, set] : portion.sets)
            job.counters.at(counter).set = set;
    }
}

void Renderer::prepare(Job& job, Portion& portion) {
    const Picture& picture = job.picture;
    portion.triangles.clear();
    portion.values.clear();
    portion.sets.clear();
    portion.masked = false;
    std::size_t left = portion.shapes;
    unsigned n = portion.first;
    for (std::size_t d = portion.draw; left; d++, n = 0) {
        const Draw& draw = job.draws[d];
        const State& state = draw.state;
        const std::uint32_t clip = state.clip[0] >> 30;
        if (clip == 1)
            continue;
        for (; n < draw.corners.size() / draw.ends && left; n++, left--) {
            const std::size_t first = portion.triangles.size();
            set_up(draw, n, picture, portion);
            for (std::size_t k = first; k < portion.triangles.size(); k++) {
                Triangle& t = portion.triangles[k];
                const std::uint32_t pass = t.front >> 25 & 7;
                if (pass > kMaskUpdate && pass != kDepthReplace)
                    throw GpuUnknown("a primitive with " + hex_number(t.front));
                if (pass == kMaskUpdate) {
                    portion.masked = true;
                    t.shading = &job.none;
                } else if (t.front & kNoShader) {
                    t.shading = &job.none;
                } else {
                    if (job.shaded[d].failure)
                        std::rethrow_exception(job.shaded[d].failure);
                    t.shading = t.behind && job.shaded[d].behind ? job.shaded[d].behind : job.shaded[d].shading;
                }
                if (t.front & kVisibility) {
                    if (const std::pair now{counter_of(t.front, t.index), (t.front & kSetVisible) != 0};
                        portion.sets.empty() || portion.sets.back() != now)
                        portion.sets.push_back(now);
                }
                t.right = std::min(t.right, static_cast<int>(picture.width) - 1);
                t.bottom = std::min(t.bottom, static_cast<int>(picture.height) - 1);
                t.kept_out = clip == 3 ? &state : nullptr;
                if (clip == 2) {
                    t.left = std::max(t.left, static_cast<int>((state.clip[0] >> 16 & 0xFF) * kTile));
                    t.top = std::max(t.top, static_cast<int>((state.clip[1] >> 16 & 0xFF) * kTile));
                    t.right = std::min(t.right, static_cast<int>(((state.clip[0] & 0xFF) + 1) * kTile) - 1);
                    t.bottom = std::min(t.bottom, static_cast<int>(((state.clip[1] & 0xFF) + 1) * kTile) - 1);
                }
            }
        }
    }
    // The lists have their places now. The tiles are counted, then the triangles put in place.
    const unsigned across = (picture.width + kTile - 1) / kTile;
    portion.in_tiles.clear();
    portion.starts.assign(picture.tiles() + 1, 0);
    for (Triangle& t : portion.triangles) {
        t.values = portion.values.data() + t.values_at;
        const auto kept_out = [&](unsigned x, unsigned y) {
            const auto in = [](std::uint32_t range, unsigned v) {
                return v >= (range >> 16 & 0xFF) && v <= (range & 0xFF);
            };
            return in(t.kept_out->clip[0], x) && in(t.kept_out->clip[1], y);
        };
        for (int y = t.top / 32; y <= t.bottom / 32 && t.top <= t.bottom; y++) {
            for (int x = t.left / 32; x <= t.right / 32 && t.left <= t.right; x++) {
                if (!t.kept_out || !kept_out(static_cast<unsigned>(x), static_cast<unsigned>(y))) {
                    const std::uint32_t tile = static_cast<unsigned>(y) * across + static_cast<unsigned>(x);
                    portion.starts[tile + 1]++;
                    portion.in_tiles.emplace_back(tile, &t);
                }
            }
        }
    }
    std::partial_sum(portion.starts.begin(), portion.starts.end(), portion.starts.begin());
    portion.binned.resize(portion.in_tiles.size());
    // Each start moves on to the next one's place, and all of them back at the end
    for (const auto& [tile, triangle] : portion.in_tiles)
        portion.binned[portion.starts[tile]++] = triangle;
    std::copy_backward(portion.starts.begin(), portion.starts.end() - 1, portion.starts.end());
    portion.starts[0] = 0;
}

// Numbers for what the tiles share, so that the words of a tile are few.
void Renderer::number_looks(Job& job) {
    looks_.next();
    std::vector<std::uint32_t> words;
    const auto add = [&](auto... value) { (words.push_back(static_cast<std::uint32_t>(value)), ...); };
    const auto add_number = [&](std::uint64_t value) { add(value, value >> 32); };
    const auto look = [&] {
        bool made = false;
        std::uint64_t& number = looks_.of(words, made);
        if (made)
            number = ++looks_given_;
        words.clear();
        return number;
    };
    Picture& p = job.picture;
    p.number = looks_.now();
    p.repeats = p.colour.written() && !p.every && !p.halved && !p.surface.loads() && !p.surface.stores() &&
                !p.tallied && !p.reads_memory && !p.writes_memory && !p.background.reads_memory &&
                p.background.pipes.empty() && p.background.per_sample.empty() && !p.background.each_tile &&
                std::ranges::all_of(p.shadings, [](const Shading& s) { return s.pipes.empty() && !s.each_tile; });
    if (!p.repeats)
        return;
    add(0, p.width, p.height, p.words, p.samples, std::bit_cast<std::uint32_t>(p.depth), p.stencil, p.mask, p.masked);
    for (unsigned n = 0; n < p.samples; n++)
        add(p.sample_x[n], p.sample_y[n]);
    p.look = look();
    for (Shading& s : p.shadings) {
        add(1);
        add_number(s.number);
        for (const Texture* const texture : s.textures)
            add_number(texture->number);
        for (const Shading::Input& i : s.inputs) {
            add(i.value, i.channels, i.given, i.format, i.value_inside, i.place, i.place_inside, i.divisor, i.cube,
                i.as, i.share.count, std::bit_cast<std::uint32_t>(i.share.of), i.registers);
            add_number(i.texture ? i.texture->number : 0);
        }
        s.look = look();
    }
}

void Renderer::draw_picture(Job& job, Hand& hand) {
    job.later.load();
    if (job.number) {  // drawn apart
        ram_gate::open(job.kept, ram_gate::Changes::None);
        {
            const std::lock_guard lock(mutex_);
            job.loaded = true;
        }
        drawn_.notify_all();
    }
    prepare(job, hand);
    const auto looks_around = [](Shading& s) {
        using Operation = UsseInstruction::Operation;
        for (const UsseInstruction& op : s.program->instructions)
            s.pieces |= op.operation == Operation::SlopeX || op.operation == Operation::SlopeY;
        for (const Texture* const texture : s.textures)
            s.pieces |= texture->asks_level();
        for (const Shading::Input& i : s.inputs)
            s.pieces |= i.texture && i.texture->asks_level();
    };
    looks_around(job.picture.background);
    for (Shading& s : job.picture.shadings)
        looks_around(s);
    if (!job.quick) {  // for those it is not worth it
        number_looks(job);
        if (kept_bytes() > keep_at_most_) {
            kept_tiles_.clear();
            kept_words_ = 0;
        }
    }
    Picture& picture = job.picture;
    const unsigned across = (picture.width + kTile - 1) / kTile;
    const auto kept_at = [&](unsigned x, unsigned y) { return std::size_t{y} * kTilesAcross + x; };
    if (const std::size_t all = kept_at(0, (picture.height + kTile - 1) / kTile);
        picture.repeats && kept_tiles_.size() < all)
        kept_tiles_.resize(all);
    const auto draw_one = [&](unsigned worker, std::size_t n) {
        const auto x = static_cast<unsigned>(n % across);
        const auto y = static_cast<unsigned>(n / across);
        draw_tile(picture, x, y, *hand.tiles[worker], picture.repeats ? &kept_tiles_[kept_at(x, y)] : nullptr);
        if (!picture.work.empty()) {
            const Tile& tile = *hand.tiles[worker];
            const double pixels =
                double{1} * std::min(kTile, picture.width - x * kTile) * std::min(kTile, picture.height - y * kTile);
            picture.work[n] = tile.work + tile.opaque_work * std::min(1.0, pixels / std::max(1.0, tile.opaque_pixels));
        }
    };
    if (picture.writes_memory || picture.surface.overlaps()) {
        for (std::size_t n = 0; n < picture.tiles(); n++)  // what they leave goes there in their order
            draw_one(0, n);
    } else {
        hand.workers.run(picture.tiles(), draw_one);
    }
    for (const auto& [number, counter] : job.counters) {
        for (unsigned core = 0; core < UsseMachine::kCores; core++) {
            const std::uint32_t seen = job.counts[number * UsseMachine::kCores + core].load();
            if (!seen)
                continue;
            if (!counter.at[core]) {
                asking(kAsksDepths,
                       [&] { throw GpuMemory(bus_, picture.directory).fault("needs", counter.address[core]); });
            }
            std::uint32_t value = 1;
            if (!counter.set) {
                std::memcpy(&value, counter.at[core], 4);
                value += seen;
            }
            std::memcpy(counter.at[core], &value, 4);
        }
    }
}

void Renderer::hand_over(std::unique_ptr<Job>& job) {
    Picture& picture = job->picture;
    // Every place that the picture is drawn to, or read from while it is drawn
    const auto for_places = [&](auto&& work) {
        picture.colour.for_pages(work);
        picture.surface.for_pages(work);
        for (auto& [number, counter] : job->counters) {
            for (std::uint8_t*& at : counter.at) {
                if (at)
                    work(at);
            }
        }
    };
    bool gated = apart_ && !picture.tallied && !picture.reads_memory && !picture.writes_memory &&
                 !picture.background.reads_memory;
    if (gated)
        for_places([&](std::uint8_t*& at) { gated = gated && ram_gate::inside(at); });
    if (!gated) {
        finish();
        {  // where it writes to is not known before
            std::unique_lock lock(mutex_);
            drawn_.wait(lock, [&] { return turns_.empty(); });
        }
        draw_picture(*job, *hands_[0]);
        return;
    }
    for_places([&](std::uint8_t*& at) {
        job->places.push_back(at - reinterpret_cast<std::uintptr_t>(at) % ram_gate::kPage);  // its page
        at = ram_gate::inside(at);
    });
    const auto in_order = [](std::vector<std::uint8_t*>& pages) {
        std::ranges::sort(pages);
        const auto repeated = std::ranges::unique(pages);
        pages.erase(repeated.begin(), repeated.end());
    };
    // Vertices may lie in the same page as the beginning or the end of the surface: whoever works them out need not
    // wait.
    const std::vector<std::uint8_t*> each = job->places;
    in_order(job->places);
    if (std::vector<std::uint8_t*> pages; picture.colour.written()) {
        picture.colour.for_pages([&](std::uint8_t*&) { pages.push_back(each[pages.size()]); });  // which come first
        const auto add = [&](std::size_t n) {
            const ram_gate::Part part{
                pages[n], n ? 0 : picture.colour.before(),
                n + 1 == pages.size() ? picture.colour.end() : static_cast<std::uint32_t>(ram_gate::kPage)};
            if (part.to - part.from < ram_gate::kPage && std::count(each.begin(), each.end(), part.page) == 1)
                job->parts.push_back(part);
        };
        if (!pages.empty())
            add(0);
        if (pages.size() > 1)
            add(pages.size() - 1);
    }
    std::copy_if(job->places.begin(), job->places.end(), std::back_inserter(job->whole), [&](const std::uint8_t* page) {
        return std::none_of(job->parts.begin(), job->parts.end(),
                            [&](const ram_gate::Part& part) { return part.page == page; });
    });
    job->closed = job->places;
    job->closed.insert(job->closed.end(), job->later.pages.begin(), job->later.pages.end());
    in_order(job->closed);
    std::set_difference(job->closed.begin(), job->closed.end(), job->places.begin(), job->places.end(),
                        std::back_inserter(job->kept));
    job->textures = textures_.used();
    job->loads = job->later.loads();
    constexpr unsigned kSmall = 4;  // tiles
    job->quick = ((picture.width + kTile - 1) / kTile) * ((picture.height + kTile - 1) / kTile) <= kSmall;
    constexpr std::uint64_t kWaiting = 16;  // pictures, each with its triangles
    if (handed_ >= kWaiting)
        wait_for(handed_ + 1 - kWaiting);
    ram_gate::close(job->whole);
    ram_gate::close(job->parts);
    ram_gate::close(job->kept, ram_gate::Changes::None);
    job->number = ++handed_;
    std::vector<std::shared_ptr<const Texture>> released;
    {
        const std::lock_guard lock(mutex_);
        for (const std::unique_ptr<Job>& other : jobs_) {
            if (!other->done && job->follows(*other))
                job->after.push_back(other->number);
        }
        for (const Turn* const turn : turns_) {
            if (Job::share(job->places, turn->pages()))
                job->turns.push_back(turn);
        }
        urgent_ += job->quick;
        jobs_.push_back(std::move(job));
        released.swap(released_);
    }
    more_.notify_all();
}

void Renderer::draw_jobs(bool quick) {
    std::unique_lock lock(mutex_);
    while (true) {
        const auto next = std::ranges::find_if(jobs_, [&](const auto& one) {
            return one->quick == quick && !one->begun && one->after.empty() && one->turns.empty();
        });
        if (next == jobs_.end()) {
            if (stop_ && jobs_.empty())
                return;
            more_.wait(lock);
            continue;
        }
        Job* const job = next->get();
        job->begun = true;
        lock.unlock();
        std::exception_ptr failure;
        try {
            draw_picture(*job, *hands_[quick]);
        } catch (...) {
            failure = std::current_exception();
        }
        ram_gate::open(job->whole);
        ram_gate::open(job->parts);
        if (!job->loaded)  // it failed
            ram_gate::open(job->kept, ram_gate::Changes::None);
        lock.lock();
        job->done = true;
        urgent_ -= job->quick;
        if (failure && (!failure_ || job->number < failed_)) {
            failure_ = failure;
            failed_ = job->number;
        }
        for (const std::unique_ptr<Job>& other : jobs_)
            std::erase(other->after, job->number);
        for (Turn* const turn : turns_)
            std::erase(turn->after, job->number);
        std::vector<std::unique_ptr<Job>> past;
        while (!jobs_.empty() && jobs_.front()->done) {
            past.push_back(std::move(jobs_.front()));
            jobs_.pop_front();
            std::vector<std::shared_ptr<const Texture>>& textures = past.back()->textures;
            std::ranges::move(textures, std::back_inserter(released_));
            finished_++;
        }
        more_.notify_all();
        drawn_.notify_all();
        lock.unlock();
        past.clear();
        lock.lock();
    }
}

void Renderer::wait_for(std::uint64_t picture) {
    std::unique_lock lock(mutex_);
    drawn_.wait(lock, [&] { return finished_ >= picture; });
}

// Until it has loaded its textures and does not need them from the cache any more. Those before it may be large ones
// that have nothing to do with it.
void Renderer::wait_for_loads(std::uint64_t picture) {
    std::unique_lock lock(mutex_);
    drawn_.wait(lock, [&] {
        return finished_ >= picture || std::ranges::any_of(jobs_, [&](const auto& job) {
                   return job->number == picture && (job->loaded || job->done);
               });
    });
}

void Renderer::frame() {
    if (!handed_)
        return;
    const std::uint64_t before = std::exchange(last_frame_, handed_);
    wait_for(before);
    const std::lock_guard lock(mutex_);
    if (failure_ && failed_ <= before)
        std::rethrow_exception(std::exchange(failure_, nullptr));
}

void Renderer::finish() {
    wait_for(handed_);
    const std::lock_guard lock(mutex_);
    if (failure_)
        std::rethrow_exception(std::exchange(failure_, nullptr));
}

std::shared_ptr<ram_gate::Turn> Renderer::turn(std::span<const std::span<const std::uint8_t>> of) {
    if (!apart_)
        return nullptr;
    std::vector<std::uint8_t*> pages;
    for (const std::span<const std::uint8_t> one : of) {
        auto* const first = const_cast<std::uint8_t*>(one.data());
        const std::size_t before = reinterpret_cast<std::uintptr_t>(first) % ram_gate::kPage;
        for (std::size_t at = 0; at < before + one.size(); at += ram_gate::kPage)
            pages.push_back(first - before + at);
    }
    std::ranges::sort(pages);
    const auto repeated = std::ranges::unique(pages);
    pages.erase(repeated.begin(), repeated.end());
    const auto turn = std::make_shared<Turn>(alive_, std::move(pages));
    const std::lock_guard lock(mutex_);
    for (const std::unique_ptr<Job>& job : jobs_) {
        if (!job->done && Job::share(job->places, turn->pages()))
            turn->after.push_back(job->number);
    }
    turns_.push_back(turn.get());
    return turn;
}

void Renderer::apart(bool on) {
    finish();
    apart_ = on;
    for (const bool quick : {false, true}) {
        if (on && !artists_[quick].joinable())
            artists_[quick] = std::thread([this, quick] { draw_jobs(quick); });
    }
}

bool Renderer::Tile::same_in_all(unsigned line) const {
    for (unsigned row = 0; row < 2; row++) {
        std::uint32_t any = 0;
        for (unsigned k = 0; k < samples; k++)
            any |= covered[k][line + row];
        for (unsigned o = 0; o < words; o++) {
            const auto at = std::size_t{(o * kTile + line + row) * kTile};
            for (unsigned k = 1; k < samples; k++) {
                if (unlike(&sample[0].colour[at], &sample[k].colour[at]) & any)
                    return false;
            }
        }
    }
    return true;
}

bool Renderer::Tile::describe(const Picture& picture) {
    constexpr std::size_t kMost = 4096;  // words
    key.clear();
    const auto add = [&](const auto&... value) { (key.push_back(static_cast<std::uint32_t>(value)), ...); };
    const auto add_floats = [&](const float* v, std::size_t count) {
        const std::size_t at = key.size();
        key.resize(at + count);
        std::memcpy(key.data() + at, v, count * sizeof *v);  // there may be none
    };
    const auto add_all = [&](const auto& of) {
        const auto words_of = std::bit_cast<std::array<std::uint32_t, sizeof of / 4>>(of);
        key.insert(key.end(), words_of.begin(), words_of.end());
    };
    add(picture.look, picture.look >> 32);
    for (const Triangle* const triangle : triangles) {
        const Triangle& t = *triangle;
        if ((t.front & kVisibility) || key.size() > kMost)
            return false;
        add(t.shading->look, t.shading->look >> 32, t.front, t.stencil, t.x[0], t.y[0], t.x[1], t.y[1], t.x[2], t.y[2],
            t.left, t.top, t.right, t.bottom,
            (t.flat ? std::bit_cast<std::uint32_t>(t.w[0]) >> 23 << 16 | 1u << 8 : 0) | std::uint32_t{t.kind});
        add_all(t.between);
        add_all(t.depth);
        if (!t.flat)
            add_floats(t.w, 3);
        add_floats(t.values, t.held);
    }
    // The background has given all the samples of a pixel the same.
    const auto all = static_cast<std::ptrdiff_t>(std::size_t{words} * kTile * kTile);
    key.insert(key.end(), sample[0].colour.begin(), sample[0].colour.begin() + all);
    return true;
}

void Renderer::Tile::worked(const Triangle* triangle, double lanes, double instructions) {
    if (!triangle)
        return;
    const double all = std::max(1.55 * lanes, instructions);  // as in PictureTime
    const bool opaque = (triangle->front >> 25 & 7) == 0;
    (opaque ? opaque_work : work) += all;
    opaque_pixels += opaque ? lanes : 0;
}

template <typename Bits, typename Work>
void Renderer::Tile::groups(const Shading& shading, unsigned first, unsigned last, std::uint32_t columns,
                            const Bits& bits, const Work& work) {
    group.count = 0;
    for (unsigned line = first; line <= last; line += 2) {
        std::uint32_t upper = bits(line) & columns;
        std::uint32_t lower = bits(line + 1) & columns;
        if (!(upper | lower))
            continue;
        for (unsigned x = 0; x < kTile; x += 8) {
            const bool any = (upper | lower) >> x & 255;
            const bool above = shading.pieces ? any : upper >> x & 255;
            const bool below = shading.pieces ? any : lower >> x & 255;
            if (group.count + above + below > Group::kMost) {
                work();
                group.count = 0;
            }
            if (above)
                group.add(line, x);
            if (below)
                group.add(line + 1, x);
        }
    }
    if (group.count)
        work();
}

void Renderer::Tile::hold(unsigned at_samples) {
    for (const UsseMachine::Write& what : machine.writes()) {
        const unsigned line = group.line[what.lane / 8];
        const unsigned x = group.first[what.lane / 8] + what.lane % 8;
        unsigned seen = 0;
        for (unsigned k = 0; k < samples; k++)
            seen |= (covered[k][line] >> x & 1) << k;
        seen &= at_samples;
        if (seen)
            held.push_back({what, static_cast<std::uint16_t>(line * kTile + x), static_cast<std::uint8_t>(seen)});
    }
}

void Renderer::Tile::hide() {
    std::erase_if(held, [&](Held& h) {
        unsigned over = 0;
        for (unsigned k = 0; k < samples; k++)
            over |= (covered[k][h.pixel / kTile] >> h.pixel % kTile & 1) << k;
        h.samples &= static_cast<std::uint8_t>(~over);
        return !h.samples;
    });
}

void Renderer::Tile::leave_held(std::size_t from) {
    for (std::size_t n = from; n < held.size(); n++)
        leave(*view, held[n].what);
    held.resize(std::min(from, held.size()));
}

void Renderer::Tile::wait(const Triangle& triangle, unsigned first, unsigned last) {
    waiting.push_back({&triangle, first, last, waiting_lines.size()});
    for (unsigned k = 0; k < samples; k++)
        waiting_lines.insert(waiting_lines.end(), covered[k].begin() + first, covered[k].begin() + last + 1);
}

void Renderer::Tile::part(const Shading& shading, unsigned first, unsigned last) {
    for (unsigned line = first; line <= last; line++) {
        std::uint32_t whole = ~0u;
        std::uint32_t some = 0;
        for (unsigned k = 0; k < samples; k++) {
            whole &= covered[k][line];
            some |= covered[k][line];
        }
        if (!shading.needs_there)
            parted[line] &= ~whole;
        parted[line] |= some & ~whole;
    }
}

bool Renderer::Tile::covers(const Shading& shading) const {
    if (shading.needs_there || !shading.pipes.empty() || shading.each_tile)
        return false;
    for (unsigned o = 0; o < words; o++) {
        if (shading.program->results[o].untouched)
            return false;
    }
    return true;
}

void Renderer::Tile::shade_waiting(unsigned tile_x, unsigned tile_y) {
    // From the last to the first: what those after it cover is not seen of it.
    seen_lines = waiting_lines;
    std::array<Covered, kSamples> over{};
    for (const Waiting& one : std::views::reverse(waiting)) {
        const Shading& shading = *one.triangle->shading;
        const bool all = covers(shading);
        std::size_t at = one.at;
        for (unsigned k = 0; k < samples; k++) {
            for (unsigned line = one.first; line <= one.last; line++, at++) {
                seen_lines[at] &= ~over[k][line];
                if (all)
                    over[k][line] |= waiting_lines[at];
            }
        }
        // Its program can look at the colours beside a pixel, so those have to be there as well.
        if (shading.needs_there && shading.pieces)
            over = {};
    }
    for (const Waiting& one : waiting) {
        Shading& shading = *one.triangle->shading;
        const std::size_t lines = one.last + 1 - one.first;
        const auto seen = std::span(seen_lines).subspan(one.at, lines * samples);
        if (std::ranges::all_of(seen, [](std::uint32_t line) { return line == 0; }))
            continue;
        for (unsigned k = 0; k < samples; k++) {
            std::ranges::copy(seen.subspan(k * lines, lines), covered[k].begin() + one.first);
            if (shading.inside)
                std::copy_n(&waiting_lines[one.at + k * lines], lines, shape[k].begin() + one.first);
        }
        shade(shading, one.triangle, tile_x, tile_y, one.first, one.last, [](unsigned) {});
    }
    waiting.clear();
    waiting_lines.clear();
}

// What the program gave the group's pixels goes to one of their samples.
template <typename After>
void Renderer::Tile::place(unsigned k, const After& after) {
    const auto& results = program->results;
    after(k);
    const Covered& here = covered[k];
    for (unsigned o = 0; o < words; o++) {
        if (results[o].untouched)
            continue;
        const std::uint32_t* const colours = results[o].same ? nullptr : machine.result(*program, o);
        group.eights([&](unsigned lane, unsigned line, unsigned x) {
            std::uint32_t* const to = &sample[k].colour[(o * kTile + line) * kTile + x];
            const unsigned bits = here[line] >> x & 255;
            if (!colours) {
                place_colour(to - x, results[o].value, bits << x);
            } else if (bits == 255) {
                std::memcpy(to, colours + lane, 8 * sizeof *to);
            } else if (bits) {
                place_eight(to, colours + lane, bits);
            }
        });
    }
}

template <typename After>
void Renderer::Tile::shade(Shading& shading, const Triangle* t, unsigned tile_x, unsigned tile_y, unsigned first,
                           unsigned last, const After& after) {
    const auto& results = shading.program->results;
    if (shading.plain) {
        if (shading.tally) {
            std::uint64_t pixels = 0;
            for (unsigned line = first; line <= last; line++) {
                std::uint32_t any = 0;
                for (unsigned k = 0; k < samples; k++)
                    any |= covered[k][line];
                pixels += static_cast<unsigned>(std::popcount(any));
            }
            shading.tally->lanes += pixels;
            const std::uint64_t instructions = pixels * (shading.program->instructions.size() - shading.program->added);
            shading.tally->instructions += instructions;
            worked(t, static_cast<double>(pixels), static_cast<double>(instructions));
        }
        for (unsigned k = 0; k < samples; k++) {
            for (unsigned o = 0; o < words; o++) {
                for (unsigned line = first; line <= last && results[o].same; line++)
                    place_colour(&sample[k].colour[(o * kTile + line) * kTile], results[o].value, covered[k][line]);
            }
        }
        return;
    }
    if (t) {
        const double left = tile_x * kTile;
        const double top = tile_y * kTile;
        if (!t->flat)
            w = t->between.value(t->w, left, top);
        planes.resize(t->held / 3);
        first_like.resize(planes.size());
        repeats = false;
        for (std::size_t n = 0; n < planes.size(); n++) {
            const float* const values = t->values + 3 * n;
            const auto same_bits = [](float a, float b) {
                return std::bit_cast<std::uint32_t>(a) == std::bit_cast<std::uint32_t>(b);
            };
            std::size_t like = 0;
            while (like < n && !std::equal(values, values + 3, t->values + 3 * like, same_bits))
                like++;
            first_like[n] = static_cast<std::uint8_t>(like);
            if (like == n) {
                planes[n] = t->between.value(values, left, top);
            } else {
                repeats = true;
            }
        }
    }
    program = shading.program.get();
    uniforms = &shading.uniforms;
    if (!shading.per_sample.empty())
        return shade_samples(shading, t, tile_x, tile_y, first, last, after);
    if (shading.pipes.empty() && !shading.each_tile)
        return shade_on(shading, t, tile_x, tile_y, first, last, ~0u, after);
    // One of the chip's tiles after the other, and of these each quarter, which has a pipe of its own
    const auto shade_part = [&](unsigned x, unsigned y, unsigned across, unsigned down) {
        const unsigned from = std::max(first, y);
        const unsigned to = std::min(last, y + down - 1);
        if (from < to)
            shade_on(shading, t, tile_x, tile_y, from, to, ~0u >> (32 - across) << x, after);
    };
    for (unsigned y = 0; y < kTile; y += high) {
        for (unsigned x = 0; x < kTile; x += wide) {
            if (last < y || first >= y + high)
                continue;
            for (unsigned pipe = 0; pipe < UsseMachine::kPipes && !shading.pipes.empty(); pipe++) {
                Shading::OnPipe& on =
                    shading.pipes[cores[y / high * (kTile / wide) + x / wide] * UsseMachine::kPipes + pipe];
                program = on.program.get();
                uniforms = &on.uniforms;
                shade_part(x + pipe % 2 * (wide / 2), y + pipe / 2 * (high / 2), wide / 2, high / 2);
            }
            if (!shading.each_tile)
                continue;
            of_tile = shading.before;
            machine.temporary[kUsseTile][0] = name_of(tile_x * kTile + x, tile_y * kTile + y);
            machine.run(*shading.each_tile, of_tile, {}, 1, view ? &*view : nullptr, false);
            for (const UsseInstruction& op : program->instructions) {
                if (op.operation == UsseInstruction::Operation::Texture &&
                    !std::equal(&of_tile[op.source[1].reg], &of_tile[op.source[1].reg] + 4,
                                &shading.uniforms[op.source[1].reg]))
                    throw GpuUnknown("a texture that depends on the tile");
            }
            uniforms = &of_tile;
            shade_part(x, y, wide, high);
        }
    }
}

// A program that asks for which samples it runs. Where one shape gave all of a pixel's samples what is there, it runs
// once for those that are covered, else for each by itself; a background always does that.
template <typename After>
void Renderer::Tile::shade_samples(Shading& shading, const Triangle* t, unsigned tile_x, unsigned tile_y,
                                   unsigned first, unsigned last, const After& after) {
    const std::array<Covered, kSamples> all = covered;
    std::array<Covered, kSamples> stay{};
    for (std::uint32_t these = 1; these < shading.per_sample.size(); these++) {
        const bool alone = std::has_single_bit(these);
        if (!t && !alone)
            continue;
        for (unsigned line = first; line <= last; line++) {
            std::uint32_t each = ~0u;  // a background
            if (t)
                each = shading.needs_there ? parted[line] : 0;
            std::uint32_t whole = ~each;
            for (unsigned k = 0; k < samples; k++)
                whole &= these >> k & 1 ? all[k][line] : ~all[k][line];
            for (unsigned k = 0; k < samples; k++)
                covered[k][line] = these >> k & 1 ? whole | (alone ? all[k][line] & each : 0) : 0;
        }
        program = shading.per_sample[these].program.get();
        uniforms = &shading.per_sample[these].uniforms;
        const auto one = static_cast<unsigned>(std::countr_zero(these));
        groups(
            shading, first, last, ~0u, [&](unsigned line) { return covered[one][line]; },
            [&] {
                run(shading, t, tile_x, tile_y, sample[one]);
                for (unsigned k = one; k < samples; k++) {
                    if (these >> k & 1)
                        place(k, after);
                }
                if (shading.writes_memory)
                    hold(these);
            });
        for (unsigned k = 0; k < samples; k++) {
            for (unsigned line = first; line <= last; line++)
                stay[k][line] |= covered[k][line];
        }
    }
    for (unsigned k = 0; k < samples; k++)
        std::copy(stay[k].begin() + first, stay[k].begin() + last + 1, covered[k].begin() + first);
}

template <typename After>
void Renderer::Tile::shade_on(Shading& shading, const Triangle* t, unsigned tile_x, unsigned tile_y, unsigned first,
                              unsigned last, std::uint32_t columns, const After& after) {
    // A pixel's samples only differ in what is there already: mostly they are shaded once.
    std::uint32_t once = ~0u;  // a bit for each line
    for (unsigned line = first; line <= last && samples > 1 && shading.needs_there; line += 2) {
        if (!same_in_all(line))
            once &= ~(3u << line);
    }
    groups(
        shading, first, last, columns,
        [&](unsigned line) {
            std::uint32_t any = 0;
            for (unsigned k = 0; k < samples && (once >> line & 1); k++)
                any |= covered[k][line];
            return any;
        },
        [&] {
            run(shading, t, tile_x, tile_y, sample[0]);
            for (unsigned k = 0; k < samples; k++)
                place(k, after);
            if (shading.writes_memory)
                hold(~0u);
        });
    for (unsigned k = 0; k < samples && once != ~0u; k++) {
        groups(
            shading, first, last, columns, [&](unsigned line) { return once >> line & 1 ? 0 : covered[k][line]; },
            [&] {
                run(shading, t, tile_x, tile_y, sample[k]);
                place(k, after);
                if (shading.writes_memory)
                    hold(1u << k);
            });
    }
}

void Renderer::Tile::run(const Shading& s, const Triangle* t, unsigned tile_x, unsigned tile_y, const Sample& there) {
    const unsigned lanes = group.lanes();
    struct Places {
        alignas(32) float x[kLanes], y[kLanes];
        Divisors over_w;
    };
    // Where in the tile the pixels are, and what 1 / w is there: their middles, or where the only sample of each lies,
    // and the places taken inside
    Places middles_of;  // NOLINT(cppcoreguidelines-pro-type-member-init): filled where read, and large
    Places insides;     // NOLINT(cppcoreguidelines-pro-type-member-init): the same
    alignas(32) float place[3][kLanes];
    alignas(32) float value[4][kLanes];
    const float one_over = samples > 1 ? 0.0f : static_cast<float>(sample_x[0]) / kFine - 0.5f;
    const float one_below = samples > 1 ? 0.0f : static_cast<float>(sample_y[0]) / kFine - 0.5f;
    const auto places = [&](unsigned left, unsigned top, float* x, float* y) {
        group.eights([&](unsigned lane, unsigned line, unsigned first) {
            middles(left + first, x + lane);
            std::fill_n(y + lane, 8, static_cast<float>(top + line) + 0.5f + one_below);
            for (unsigned n = 0; n < 8 && one_over != 0; n++)
                x[lane + n] += one_over;
        });
    };
    const auto find_w = [&](Places& at) {
        if (t->flat)
            return;
        alignas(32) float over_w[kLanes];
        vitaemu::interpolate(w, at.x, at.y, over_w, lanes);
        find_divisors(over_w, at.over_w, lanes);
    };
    // What is to be inside is at the place of a sample that is: the second, third, fourth or first,
    // which it also is where none is.
    const bool apart = t && s.inside && samples > 1;
    alignas(32) float over[kLanes];
    alignas(32) float below[kLanes];  // how far that is from the middle
    if (t) {
        places(0, 0, middles_of.x, middles_of.y);
        find_w(middles_of);
    }
    if (apart) {
        group.eights([&](unsigned lane, unsigned line, unsigned first) {
            for (unsigned n = 0; n < 8; n++) {
                unsigned sample = 1;
                while (sample < samples && !(shape[sample][line] >> (first + n) & 1))
                    sample++;
                over[lane + n] = static_cast<float>(sample_x[sample % samples]) / kFine - 0.5f;
                below[lane + n] = static_cast<float>(sample_y[sample % samples]) / kFine - 0.5f;
            }
        });
        for (unsigned n = 0; n < lanes; n++) {
            insides.x[n] = middles_of.x[n] + over[n];
            insides.y[n] = middles_of.y[n] + below[n];
        }
        find_w(insides);
    }
    // Several textures often have the same coordinates, and a mesh values that are all 0 or 1. The first ones are kept
    // for whatever asks again.
    constexpr unsigned kKept = 16;
    alignas(32) float kept[kKept][kLanes];
    std::array<int, kKept> kept_of{};
    unsigned keeps = 0;
    const auto interpolate = [&](int from, float* to, bool inside) {
        inside = inside && apart;
        const Places& at = inside ? insides : middles_of;
        if (from >= 4 && from < kInPicture) {
            const bool in_point = from >= kInPoint;
            const std::size_t plane = first_like[static_cast<std::size_t>(in_point ? from - kInPoint : from - 4) +
                                                 (in_point ? planes.size() - 2 : 0)];
            const int name = static_cast<int>(plane) * 4 + in_point * 2 + inside;
            if (const auto known = std::find(kept_of.begin(), kept_of.begin() + keeps, name) - kept_of.begin();
                known < std::ptrdiff_t{keeps}) {
                std::copy_n(kept[known], lanes, to);
                return;
            }
            vitaemu::interpolate(planes[plane], at.x, at.y, to, lanes);
            if (!t->flat && !in_point)
                divide(to, at.over_w, lanes);
            if ((s.asks_again || repeats) && keeps < kKept) {
                std::copy_n(to, lanes, kept[keeps]);
                kept_of[keeps++] = name;
            }
            return;
        }
        alignas(32) float x[kLanes];
        alignas(32) float y[kLanes];
        places(tile_x * kTile, tile_y * kTile, x, y);
        if (from >= kInPicture) {
            for (unsigned n = 0; n < lanes; n++)
                to[n] = from == kInPicture ? x[n] / static_cast<float>(s.width) : y[n] / static_cast<float>(s.height);
            return;
        }
        if (from >= 2) {  // the depth, and 1 / w
            if (from == 3 && t->flat) {
                std::fill_n(to, lanes, t->w[0]);
            } else {
                vitaemu::interpolate(from == 2 ? t->depth.in_tile(tile_x * kTile, tile_y * kTile) : w, at.x, at.y, to,
                                     lanes);
            }
            return;
        }
        std::copy_n(from ? y : x, lanes, to);
        for (unsigned n = 0; n < lanes && inside; n++)
            to[n] += (from ? below : over)[n];
    };
    const auto registers = [&](unsigned reg) {
        return reinterpret_cast<std::uint32_t(*)[kLanes]>(&machine.primary[reg]);
    };
    unsigned reg = 0;
    for (const Shading::Input& i : s.inputs) {
        if (i.value >= 0) {
            for (unsigned c = 0; c < i.channels; c++) {
                float* const to =
                    i.format == UsseFormat::F32 ? reinterpret_cast<float*>(machine.primary[reg + c].data()) : value[c];
                if (c < i.given) {
                    interpolate(i.value + static_cast<int>(c), to, i.value_inside);
                } else {
                    std::fill_n(to, lanes, c == 3 ? 1.0f : 0.0f);
                }
            }
            if (i.format == UsseFormat::F32) {
                reg += i.channels;
            } else if (i.format == UsseFormat::F16) {
                for (unsigned c = 0; c < i.channels; c += 2) {
                    as_halves(value[c], c + 1 < i.channels ? value[c + 1] : nullptr, machine.primary[reg++].data(),
                              lanes);
                }
            } else {
                const float* const from[4] = {value[0], i.channels > 1 ? value[1] : nullptr,
                                              i.channels > 2 ? value[2] : nullptr, i.channels > 3 ? value[3] : nullptr};
                as_bytes(from, machine.primary[reg++].data(), lanes);
            }
        }
        if (i.own) {
            group.eights([&](unsigned lane, unsigned line, unsigned first) {
                surface->load_eight(tile_x * kTile + first, tile_y * kTile + line, &machine.primary[reg][lane]);
            });
            reg += i.registers;
            continue;
        }
        if (!i.texture)
            continue;
        const Texture& texture = *i.texture;
        if (i.place < 0) {  // the pixel of the same place
            const bool as_is =
                i.as == Texture::As::Stored && texture.raw == Texture::Raw::Byte && texture.floats.empty();
            group.eights([&](unsigned lane, unsigned line, unsigned first) {
                const unsigned y = std::min((tile_y * kTile + line) >> i.coarse, texture.height - 1);
                const unsigned left = tile_x * kTile + first;
                if (as_is && !i.coarse && left + 8 <= texture.width) {
                    std::memcpy(&machine.primary[reg][lane], &texture.pixels[std::size_t{y} * texture.width + left],
                                8 * sizeof(std::uint32_t));
                    return;
                }
                for (unsigned n = 0; n < 8; n++) {
                    const unsigned x = std::min((left + n) >> i.coarse, texture.width - 1);
                    if (as_is) {
                        machine.primary[reg][lane + n] = texture.pixel(x, y);
                    } else {
                        texture.pixel(x, y, lane + n, texels);
                    }
                }
            });
            if (!as_is)
                texture.registers(i.as, i.share, texels, registers(reg), lanes);
        } else {
            for (int c = 0; c < (i.cube ? 3 : 2); c++)
                interpolate(i.place + c, place[c], i.place_inside);
            if (i.divisor) {
                interpolate(i.place + static_cast<int>(i.divisor), value[0], i.place_inside);
                for (unsigned c = 0; c < 2; c++) {
                    for (unsigned n = 0; n < lanes; n++)
                        place[c][n] /= value[0][n];
                }
            }
            alignas(32) float levels[kLanes];
            const bool asks = texture.asks_level();
            if (i.cube) {
                if (asks)
                    cube_levels_of(texture, place[0], place[1], place[2], levels, lanes);
                texture.sample_cube(place[0], place[1], place[2], asks ? levels : nullptr, texels, lanes);
                texture.registers(i.as, i.share, texels, registers(reg), lanes);
            } else {
                if (asks)
                    levels_of(texture, place[0], place[1], levels, lanes);
                texture.read(i.as, i.share, place[0], place[1], asks ? levels : nullptr, registers(reg), lanes);
            }
        }
        reg += i.registers;
    }
    for (unsigned o = 0; o < words && s.needs_there; o++) {
        group.eights([&](unsigned lane, unsigned line, unsigned first) {
            std::memcpy(&machine.output[o][lane], &there.colour[(o * kTile + line) * kTile + first],
                        8 * sizeof(std::uint32_t));
        });
    }
    if (program->asks_place || program->asks_tile) {
        group.eights([&](unsigned lane, unsigned line, unsigned first) {
            for (unsigned n = 0; n < 8; n++) {
                machine.temporary[kUssePlace][lane + n] = (first + n) % wide;
                machine.temporary[kUssePlace + 1][lane + n] = line % high;
                machine.temporary[kUsseTile][lane + n] = name_of(tile_x * kTile + first, tile_y * kTile + line);
            }
        });
    }
    alignas(32) UsseMachine::Register counts;  // which of them are drawn: the others can have numbers that name nothing
    if (program->reaches || s.tally) {
        group.eights([&](unsigned lane, unsigned line, unsigned first) {
            std::uint32_t drawn = 0;
            for (unsigned k = 0; k < samples; k++)
                drawn |= covered[k][line];
            for (unsigned n = 0; n < 8; n++)
                counts[lane + n] = drawn >> (first + n) & 1 ? ~0u : 0;
        });
    }
    UsseMachine::Ran ran;
    machine.add_to(s.tally ? &ran : nullptr);
    machine.run(*program, *uniforms, s.textures, lanes, view ? &*view : nullptr, true,
                program->reaches || s.tally ? &counts : nullptr);
    machine.add_to(nullptr);
    if (s.tally) {
        s.tally->add(ran);
        worked(t, static_cast<double>(ran.lanes),
               static_cast<double>(ran.instructions) * (program->branches ? PictureTime::kApart : 1));
        std::uint64_t bytes = 0;
        std::uint64_t lines = 0;
        for (const UsseMachine::Write& what : machine.writes()) {
            if (!counts[what.lane])
                continue;
            bytes += what.size;
            lines += written.comes(what.at) ? 1 : 0;
        }
        s.tally->written += bytes;
        s.tally->lines += lines;
    }
}

namespace {
// The eight tests in their order: never, less, equal, less or equal, and what is not any of these.
template <typename T>
bool passes(std::uint32_t test, T value, T kept) {
    return (test & 1 && value < kept) || (test & 2 && value == kept) || (test & 4 && value > kept);
}

std::uint8_t changed(std::uint32_t how, std::uint8_t kept, std::uint8_t reference) {
    switch (how) {
    case 0: return kept;
    case 1: return 0;
    case 2: return reference;
    case 3: return kept == 255 ? kept : static_cast<std::uint8_t>(kept + 1);
    case 4: return kept == 0 ? kept : static_cast<std::uint8_t>(kept - 1);
    case 5: return static_cast<std::uint8_t>(~kept);
    case 6: return static_cast<std::uint8_t>(kept + 1);
    default: return static_cast<std::uint8_t>(kept - 1);
    }
}
}  // namespace

void Renderer::draw_tile(Picture& picture, unsigned tile_x, unsigned tile_y, Tile& tile, KeptTiles* kept) const {
    tile.words = picture.words;
    tile.samples = picture.samples;
    tile.sample_x = picture.sample_x;
    tile.sample_y = picture.sample_y;
    tile.surface = &picture.colour;
    tile.wide = picture.chip_wide();
    tile.high = picture.chip_high();
    for (unsigned n = 0; n < tile.cores.size(); n++) {
        tile.cores[n] = picture.core_of(tile_x * kTile + n % picture.fine_x() * tile.wide,
                                        tile_y * kTile + n / picture.fine_x() * tile.high);
    }
    if (picture.background.own)
        picture.colour.fetch(tile_x, tile_y);
    const std::size_t here = std::size_t{tile_y} * ((picture.width + kTile - 1) / kTile) + tile_x;
    // Depth goes to memory and comes from there in parts of 32 x 32 samples. Which of the tile's come from there
    const unsigned parts = picture.fine_x() * picture.fine_y();
    const unsigned part_wide = kTile / picture.fine_x();
    const unsigned part_high = kTile / picture.fine_y();
    const auto part_at = [&](unsigned p) {
        const std::size_t x = tile_x * picture.fine_x() + p % picture.fine_x();
        const std::size_t y = tile_y * picture.fine_y() + p / picture.fine_x();
        const std::size_t across = picture.depth_parts_across();
        return x < across ? y * across + x : SIZE_MAX;  // past the edge there is none
    };
    const auto part_of = [&](std::size_t at) {
        return at / kTile / part_high * picture.fine_x() + at % kTile / part_wide;
    };
    unsigned loaded = picture.surface.loads_all() ? ~0u : 0;
    if (picture.depths_before) {
        for (unsigned p = 0; p < parts; p++) {
            if (part_at(p) < picture.depths_before->size())
                loaded |= unsigned{(*picture.depths_before)[part_at(p)]} << p;
        }
    }
    // What of the samples is looked at at all. The background gives every pixel its colour.
    bool depths = loaded || picture.surface.stores();
    bool marks = depths;
    tile.written.clear();
    tile.work = tile.opaque_work = tile.opaque_pixels = 0;
    tile.triangles.clear();
    for (const Portion& portion : picture.portions) {
        tile.triangles.insert(tile.triangles.end(), portion.binned.begin() + portion.starts[here],
                              portion.binned.begin() + portion.starts[here + 1]);
    }
    for (std::size_t n = 0; n < tile.triangles.size() && !(depths && marks); n++) {
        const Triangle& t = *tile.triangles[n];
        const std::uint32_t front = t.front;
        depths |= (front >> 22 & 7) != 7 || !(front & kDepthStays) || (front & (kStencilTest | kVisibility)) ||
                  t.shading->late;
        marks |= (front & kStencilTest) || picture.masked;
    }
    depths |= picture.masked;
    for (unsigned k = 0; k < picture.samples; k++) {
        if (picture.background.needs_there)
            tile.sample[k].colour.fill(0);
        if (depths)
            tile.sample[k].depth.fill(picture.depth);
        if (marks) {
            tile.sample[k].stencil.fill(static_cast<std::uint8_t>(picture.stencil));
            tile.sample[k].mask.fill(picture.mask);
        }
    }
    tile.view.reset();
    if (picture.reads_memory || picture.writes_memory || picture.background.reads_memory)
        tile.view.emplace(bus_, picture.directory);
    tile.held.clear();
    // The samples of the tile's pixels, and where the surface in memory has them.
    const unsigned wide = std::min(kTile, picture.width - tile_x * kTile);
    const unsigned high = std::min(kTile, picture.height - tile_y * kTile);
    const auto for_samples = [&](auto&& work) {
        for (unsigned k = 0; k < picture.samples; k++) {
            const unsigned fine_x = picture.fine_x();
            const unsigned fine_y = picture.fine_y();
            const unsigned right = fine_x > 1 && picture.sample_x[k] >= kFine / 2;
            const unsigned lower = fine_y > 1 && picture.sample_y[k] >= kFine / 2;
            for (unsigned y = 0; y < high; y++) {
                for (unsigned x = 0; x < wide; x++) {
                    work(tile.sample[k], y * kTile + x, (tile_x * kTile + x) * fine_x + right,
                         (tile_y * kTile + y) * fine_y + lower);
                }
            }
        }
    };
    if (loaded) {
        for_samples([&](Tile::Sample& s, std::size_t at, unsigned x, unsigned y) {
            if (!(loaded >> part_of(at) & 1))
                return;
            DepthSurface::Sample value{s.depth[at], s.stencil[at], s.mask[at]};
            picture.surface.load(x, y, value);
            s.depth[at] = value.depth;
            s.stencil[at] = value.stencil;
            s.mask[at] = value.mask;
        });
    }
    const auto nothing = [](unsigned) {};
    if (picture.background.as_it_was) {  // which has pixels of one word
        for (unsigned n = 0; n < kTile * kTile; n += 8) {
            for (unsigned k = 0; k < picture.samples; k++) {
                if (k) {
                    std::copy_n(&tile.sample[0].colour[n], 8, &tile.sample[k].colour[n]);
                } else {
                    picture.colour.load_eight(tile_x * kTile + n % kTile, tile_y * kTile + n / kTile,
                                              &tile.sample[0].colour[n]);
                }
            }
        }
    }
    if (!picture.background.as_it_was) {
        for (unsigned k = 0; k < picture.samples; k++)
            tile.covered[k].fill(~0u);
        tile.shade(picture.background, nullptr, tile_x, tile_y, 0, kTile - 1, nothing);
    }

    tile.parted.fill(picture.background.per_sample.empty() ? 0 : ~0u);

    // The same background under the same triangles was drawn before: then the colours are known.
    if (kept && !tile.triangles.empty() && tile.describe(picture)) {
        if (const std::uint32_t* const colours = kept->find(tile.key, picture.number)) {
            picture.colour.store(colours, tile_x, tile_y);
            tiles_copied_.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        if (!kept->wanted())
            kept = nullptr;
    } else {
        kept = nullptr;
    }

    const int left = static_cast<int>(tile_x * kTile);
    const int top = static_cast<int>(tile_y * kTile);
    // Of each part for the depth, whether some shape is in it, if only at its edge and whether or not a pixel is
    unsigned touched = picture.every_tile ? (1u << parts) - 1 : 0;
    const auto touch = [&](const Triangle& t, const std::int64_t(&at_corner)[3], const std::int64_t(&across)[3],
                           const std::int64_t(&down)[3]) {
        for (unsigned p = 0; p < parts; p++) {
            const int x = static_cast<int>(p % picture.fine_x() * part_wide);
            const int y = static_cast<int>(p / picture.fine_x() * part_high);
            const int wide = static_cast<int>(part_wide);
            const int high = static_cast<int>(part_high);
            bool in = t.left < left + x + wide && t.right >= left + x && t.top < top + y + high && t.bottom >= top + y;
            for (unsigned n = 0; n < 3; n++) {
                in = in && at_corner[n] + across[n] * (across[n] > 0 ? x + wide : x) +
                                   down[n] * (down[n] > 0 ? y + high : y) >=
                               0;
            }
            touched |= unsigned{in} << p;
        }
    };
    // Programs that do nothing but give colours need not run for a pixel that something else covers later.
    const bool waits = !picture.reads_memory && !picture.writes_memory && !picture.asks_samples;
    // Of four samples the mean of 16-bit floats is only made where a pixel is parted. Of whole numbers it is the same.
    const bool some_stay = picture.samples == 4 && !picture.every && picture.colour.written() &&
                           picture.colour.channels() == Channels::Halves;
    const bool marks_parted = picture.asks_samples || some_stay;
    tile.waiting.clear();  // there are some if the last tile failed
    tile.waiting_lines.clear();
    for (const Triangle* const triangle : tile.triangles) {
        const Triangle& t = *triangle;
        // Each side: its value at the samples of the tile's first pixel, and per pixel across and down.
        std::int64_t start[Tile::kSamples][3];
        std::int64_t at_corner[3];
        std::int64_t across[3];
        std::int64_t down[3];
        std::int64_t furthest = 0;
        // The pixels that it may have
        const int left_most = t.left;
        const int right_most = t.right;
        const int upper_most = t.top;
        const int lower_most = t.bottom;
        const bool lies = t.kind == Triangle::Lying;
        const bool stands = t.kind == Triangle::Standing;
        bool outside = false;
        bool everywhere = left_most <= left && upper_most <= top && right_most >= left + 31 && lower_most >= top + 31;
        if (lies)
            everywhere &= t.x[0] <= left * kFine && t.x[1] >= (left + 32) * kFine;
        if (stands)
            everywhere &= t.y[0] <= top * kFine && t.y[1] >= (top + 32) * kFine;
        for (unsigned n = 0; n < 3; n++) {
            const bool line = t.kind != Triangle::Filled;
            const bool turned = line && n == 1;
            const bool none = line && n == 2;  // a line has no third side
            unsigned from = n;                 // the corner that its value is counted from
            if (line)
                from = n ? 2 : 0;
            const unsigned to = turned ? 0 : (n + 1) % 3;
            const std::int64_t dx = none ? 0 : t.x[to] - t.x[n];
            const std::int64_t dy = none ? 0 : t.y[to] - t.y[n];
            const bool owns = dy < 0 || (dy == 0 && dx >= 0);  // a pixel right on a left or an upper side
            across[n] = -dy * kFine;
            down[n] = dx * kFine;
            at_corner[n] = dx * (top * kFine - t.y[from]) - dy * (left * kFine - t.x[from]);
            bool all_outside = true;
            for (unsigned k = 0; k < picture.samples; k++) {
                start[k][n] = dx * (top * kFine + picture.sample_y[k] - t.y[from]) -
                              dy * (left * kFine + picture.sample_x[k] - t.x[from]) - (owns ? 0 : 1);
                const std::int64_t most =
                    start[k][n] + std::max<std::int64_t>(across[n], 0) * 31 + std::max<std::int64_t>(down[n], 0) * 31;
                const std::int64_t least =
                    start[k][n] + std::min<std::int64_t>(across[n], 0) * 31 + std::min<std::int64_t>(down[n], 0) * 31;
                all_outside &= most < 0;
                everywhere &= least >= 0;
                furthest = std::max({furthest, most, -least});
            }
            outside |= all_outside;
        }
        if (picture.surface.stores())
            touch(t, at_corner, across, down);
        if (outside)
            continue;
        if (t.shading->late)  // its program has to have the colours that are there
            tile.shade_waiting(tile_x, tile_y);
        const std::uint32_t front = t.front;
        const std::uint32_t compare = front >> 22 & 7;
        const std::uint32_t pass = front >> 25 & 7;
        const bool deep = compare != 7 || !(front & kDepthStays);
        const bool stencils = front & kStencilTest;
        const bool visible = front & kVisibility;
        const bool tested = deep || stencils || visible || picture.masked;
        const std::uint32_t counter = (front >> 12 & 3) << 12;  // the rest of the index is below

        const TilePlane depth = t.depth.in_tile(left, top);
        const auto row_of = [&](unsigned k, unsigned line) {
            return DepthRow{depth, static_cast<float>(picture.sample_x[k]) / kFine,
                            static_cast<float>(line) + static_cast<float>(picture.sample_y[k]) / kFine, compare,
                            (front & kDepthStays) != 0};
        };
        const auto see = [&](unsigned line, std::uint32_t bits) {
            for (unsigned x = 0; x < kTile && visible && bits; x += tile.wide) {
                if (const std::uint32_t here = bits & ~0u >> (32 - tile.wide) << x) {
                    picture
                        .counts[(counter | t.index) * UsseMachine::kCores +
                                tile.cores[line / tile.high * picture.fine_x() + x / tile.wide]]
                        .fetch_add(static_cast<std::uint32_t>(std::popcount(here)), std::memory_order_relaxed);
                }
            }
        };
        const auto masked_out = [&](unsigned k, unsigned line, unsigned from, unsigned count) {
            std::uint32_t out = 0;
            for (unsigned n = from; n < from + count && picture.masked; n++)
                out |= std::uint32_t{!tile.sample[k].mask[line * kTile + n]} << n;
            return out;
        };
        // Whether a pixel passes stencil and depth. What changes them is done as well. lane: where
        // the program had it, if that is done and has said what stays, or below 0.
        const auto one = [&](unsigned k, unsigned line, unsigned n, int lane) {
            if (lane >= 0 && tile.machine.killed(static_cast<unsigned>(lane)))
                return false;
            Tile::Sample& sample = tile.sample[k];
            const std::size_t at = std::size_t{line} * kTile + n;
            float z = row_of(k, line).depth_at(n);
            if (lane >= 0)
                tile.machine.replaced(static_cast<unsigned>(lane), z);
            z = z > 0 ? z : 0.0f;
            const std::uint32_t s = t.stencil;
            const std::uint32_t compared = s >> 8 & 0xFF;
            const auto reference = static_cast<std::uint8_t>(front);
            std::uint8_t& there = sample.stencil[at];
            const bool stays = !stencils || passes<std::uint32_t>(s >> 25 & 7, reference & compared, there & compared);
            const bool nearer = stays && passes(compare, z, sample.depth[at]);
            if (stencils) {
                unsigned at_bit = 16;  // of what is done, by which test fails if one does
                if (!stays) {
                    at_bit = 22;
                } else if (!nearer) {
                    at_bit = 19;
                }
                const std::uint8_t now = changed(s >> at_bit & 7, there, reference);
                there = static_cast<std::uint8_t>((there & ~s) | (now & s));
            }
            if (nearer && !(front & kDepthStays))
                sample.depth[at] = z;
            return nearer;
        };
        // Of the covered pixels of a line, those that pass mask, stencil and depth
        const auto test = [&](unsigned k, unsigned line) {
            std::uint32_t& covered = tile.covered[k][line];
            covered &= ~masked_out(k, line, 0, kTile);
            if (!stencils) {
                covered = test_depth(row_of(k, line), covered, &tile.sample[k].depth[std::size_t{line} * kTile]);
            } else {
                std::uint32_t stay = 0;
                for (std::uint32_t rest = covered; rest; rest &= rest - 1) {
                    if (const auto n = static_cast<unsigned>(std::countr_zero(rest)); one(k, line, n, -1))
                        stay |= 1u << n;
                }
                covered = stay;
            }
            see(line, covered);
        };
        // The same for the pixels that the program has just run for
        const auto test_group = [&](unsigned k) {
            tile.group.eights([&](unsigned lane, unsigned line, unsigned from) {
                std::uint32_t& covered = tile.covered[k][line];
                std::uint32_t stay = 0;
                for (std::uint32_t rest = covered & ~masked_out(k, line, from, 8) & 255u << from; rest;
                     rest &= rest - 1) {
                    if (const auto n = static_cast<unsigned>(std::countr_zero(rest));
                        one(k, line, n, static_cast<int>(lane + n - from)))
                        stay |= 1u << n;
                }
                covered = (covered & ~(255u << from)) | stay;
                see(line, stay);
            });
        };

        const auto columns_of = [&](int from, int to) -> std::uint32_t {
            const int from_x = std::max(from - left, 0);
            const int to_x = std::min(to - left, 31);
            return from_x > to_x ? 0 : (~0u >> (31 - (to_x - from_x))) << from_x;
        };
        const std::uint32_t columns = columns_of(left_most, right_most);
        const int first = std::max(upper_most - top, 0) & ~1;
        const int last = std::min(lower_most - top, 31);
        if (!everywhere && first <= last && columns) {
            for (unsigned k = 0; k < picture.samples; k++) {
                Sides sides{{start[k][0], start[k][1], start[k][2]},
                            {across[0], across[1], across[2]},
                            {down[0], down[1], down[2]},
                            furthest < 1 << 30};
                inside_lines(sides, static_cast<unsigned>(first), static_cast<unsigned>(last), columns, tile.inside[k]);
            }
        }
        if (first > last)
            continue;
        const auto upper = static_cast<unsigned>(first);
        const auto lower = static_cast<unsigned>(last) | 1;
        std::uint32_t any = 0;
        for (unsigned k = 0; k < picture.samples; k++) {
            int left_end = left_most;
            int right_end = right_most;
            int upper_end = upper_most;
            int lower_end = lower_most;
            if (lies || stands) {
                const auto [least, most] = t.ends((lies ? picture.sample_x : picture.sample_y)[k]);
                int& first_end = lies ? left_end : upper_end;
                int& last_end = lies ? right_end : lower_end;
                first_end = std::max(first_end, least);
                last_end = std::min(last_end, most);
            }
            const std::uint32_t across_it =
                left_end == left_most && right_end == right_most ? columns : columns_of(left_end, right_end);
            for (unsigned line = upper; line <= lower; line++) {
                std::uint32_t& covered = tile.covered[k][line];
                const int on_screen = top + static_cast<int>(line);
                if (everywhere) {
                    covered = ~0u;
                } else if (on_screen >= upper_end && on_screen <= lower_end && across_it) {
                    covered = tile.inside[k][line] & across_it;
                } else {
                    covered = 0;
                }
                // A mask update sets or clears the mask, without any test.
                if (pass == kMaskUpdate) {
                    for (unsigned n = 0; n < kTile; n++) {
                        if (covered >> n & 1)
                            tile.sample[k].mask[std::size_t{line} * kTile + n] = t.stencil >> 25 & 1;
                    }
                    continue;
                }
                if (covered && tested && !t.shading->late)
                    test(k, line);
                if (t.shading->inside)
                    tile.shape[k][line] = covered;
                any |= covered;
            }
        }
        if (!any || !t.shading->shades)
            continue;
        if (waits && !t.shading->late) {
            tile.wait(t, upper, lower);
            if (marks_parted)
                tile.part(*t.shading, upper, lower);
            continue;
        }
        const bool opaque = pass == 0;
        if (!opaque) {  // the chip shades all that is in sight in the tile first
            tile.leave_held(0);
        } else if (!tile.held.empty()) {
            for (unsigned k = 0; k < picture.samples; k++) {  // the lines that it is not in
                std::fill_n(tile.covered[k].begin(), upper, 0u);
                std::fill(tile.covered[k].begin() + lower + 1, tile.covered[k].end(), 0u);
            }
            tile.hide();
        }
        const std::size_t held = tile.held.size();
        if (t.shading->late) {  // the program first, then the tests
            tile.shade(*t.shading, &t, tile_x, tile_y, upper, lower, test_group);
        } else {
            tile.shade(*t.shading, &t, tile_x, tile_y, upper, lower, nothing);
        }
        if (marks_parted)
            tile.part(*t.shading, upper, lower);
        if (!opaque)
            tile.leave_held(held);
    }
    tile.shade_waiting(tile_x, tile_y);
    tile.leave_held(0);

    if (picture.surface.stores() && touched) {
        for_samples([&](Tile::Sample& s, std::size_t at, unsigned x, unsigned y) {
            if (touched >> part_of(at) & 1)
                picture.surface.store(x, y, {s.depth[at], s.stencil[at], s.mask[at]});
        });
    }
    if (picture.depths_after) {
        for (unsigned p = 0; p < parts; p++) {
            if (touched >> p & 1 && part_at(p) < picture.depths_after->size())
                (*picture.depths_after)[part_at(p)] = 1;
        }
    }
    if (!picture.colour.written())
        return;
    if (picture.every) {
        // Each at its place, as if the picture had so many more pixels
        const unsigned fine_x = picture.fine_x();
        const unsigned fine_y = picture.fine_y();
        unsigned at_place[4]{};
        for (unsigned k = 0; k < picture.samples; k++) {
            at_place[(picture.sample_y[k] >= kFine / 2 ? fine_x : 0) +
                     (fine_x > 1 && picture.sample_x[k] >= kFine / 2)] = k;
        }
        std::array<std::uint32_t, 2 * kTile * kTile> part{};
        for (unsigned part_y = 0; part_y < fine_y; part_y++) {
            for (unsigned part_x = 0; part_x < fine_x; part_x++) {
                for (unsigned n = 0; n < tile.words * kTile * kTile; n++) {
                    const unsigned x = part_x * kTile + n % kTile;
                    const unsigned y = part_y * kTile + n / kTile % kTile;
                    const unsigned second = n / (kTile * kTile) * kTile * kTile;
                    part[n] = tile.sample[at_place[y % fine_y * fine_x + x % fine_x]]
                                  .colour[second + y / fine_y * kTile + x / fine_x];
                }
                picture.colour.store(part.data(), tile_x * fine_x + part_x, tile_y * fine_y + part_y);
            }
        }
        return;
    }
    if (picture.samples > 1 && picture.colour.channels() == Channels::Bytes) {
        const unsigned third = picture.samples == 4 ? 2 : 0;
        const unsigned fourth = picture.samples == 4 ? 3 : 1;  // of two samples, each counts twice
        for (unsigned n = 0; n < tile.words * kTile * kTile; n += kTile) {
            mean_of_bytes(&tile.sample[0].colour[n], &tile.sample[1].colour[n], &tile.sample[third].colour[n],
                          &tile.sample[fourth].colour[n]);
        }
    } else if (picture.samples > 1) {
        for (unsigned y = 0; y < high; y++) {
            // The chip does a pixel along with the one 8 away.
            const std::uint32_t one = some_stay ? ~tile.parted[y] : 0;
            const std::uint32_t as_it_is = one & ((one & 0x00FF'00FF) << 8 | (one >> 8 & 0x00FF'00FF));
            for (unsigned o = 0; o < tile.words; o++) {
                for (unsigned x = 0; x < wide; x++) {
                    if (as_it_is >> x & 1)
                        continue;
                    const std::size_t at = std::size_t{o * kTile + y} * kTile + x;
                    std::uint32_t of[4];
                    for (unsigned k = 0; k < picture.samples; k++)
                        of[k] = tile.sample[k].colour[at];
                    tile.sample[0].colour[at] =
                        mean_of_samples(picture.colour.channels(), tile.words == 1, {of, picture.samples});
                }
            }
        }
    }
    if (picture.halved) {  // a quarter of a tile there
        const unsigned half = kTile / 2;
        const unsigned right = tile_x % 2 * half;
        const unsigned below = tile_y % 2 * half;
        std::array<std::uint32_t, 2 * kTile * kTile> part{};
        for (unsigned o = 0; o < tile.words; o++) {
            for (unsigned y = 0; y < half; y++) {
                for (unsigned x = 0; x < half; x++) {
                    const std::uint32_t* const from =
                        &tile.sample[0].colour[std::size_t{o * kTile + 2 * y} * kTile + 2 * x];
                    const std::uint32_t of[4]{from[0], from[1], from[kTile], from[kTile + 1]};
                    part[std::size_t{o * kTile + below + y} * kTile + right + x] =
                        mean_of_samples(picture.colour.channels(), tile.words == 1, of);
                }
            }
        }
        picture.colour.store(part.data(), tile_x / 2, tile_y / 2, {right, below, half});
        return;
    }
    if (kept) {
        kept_words_.fetch_add(
            kept->keep(tile.key, {tile.sample[0].colour.data(), std::size_t{tile.words} * kTile * kTile}),
            std::memory_order_relaxed);
    }
    picture.colour.store(tile.sample[0].colour.data(), tile_x, tile_y);
}

}  // namespace vitaemu
