#include "hw/gpu/renderer.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <numeric>
#include <optional>
#include <thread>
#include <tuple>
#include <utility>

#include "core/ram_gate.h"
#include "hw/gpu/lanes.h"
#include "hw/gpu/planes.h"
#include "hw/gpu/surface.h"
#include "hw/gpu/workers.h"

namespace vitaemu {

namespace {
// A geometry command, in words, and the details of its picture, which it points at.
constexpr unsigned kFlags = 1, kBackground = 2, kDetails = 16, kTarget = 19, kSamples = 142, kStream = 148, kScreen = 160, kPlaces = 165;
// Samples: a bit for twice as many across, one for twice as many down.
constexpr std::uint32_t kFirst = 1, kTwoSamples = 0x4000'0000, kFourSamples = 0xC000'0000, kMiddle = 0x88;
constexpr unsigned kVisibilityAt = 0, kDepthBase = 5, kDepthControl = 27, kDepthAt = 28, kDepthStart = 32, kStencilStart = 33, kTileProgram = 39, kTileData = 40, kConversions = 52;
constexpr std::uint32_t kMaskStart = 0x100;    // of the word that has the stencil's start
constexpr std::uint32_t kDepthKept = 6;        // of the depth control: read before the scene, written after it
constexpr unsigned kCounters = 0x4000;         // of visibility
constexpr unsigned kDiscard = 2, kMaskUpdate = 3, kDepthReplace = 5;  // pass types; below them opaque and translucent

// Of the tiler's word about hidden surfaces.
constexpr std::uint32_t kStencilTest = 0x100, kTwoSided = 0x800, kVisibility = 0x4000, kLines = 0x38000, kSetVisible = 0x4'0000,
                        kDepthStays = 0x10'0000, kNoShader = 0x20'0000;
// Of the same word: the polygon modes that lines, points and triangles as their sides or corners
// have, whether the last pixel of a line is filled as well, and where the width less one starts.
// Points have three modes, by what tells the place in them: it goes up, is always 0, or goes down.
constexpr std::uint32_t kAsLines = 0x8000, kPlaceUp = 0x1'0000, kAsPoints = 0x1'8000, kPlaceDown = 0x2'0000, kSidesAsLines = 0x2'8000, kCornersAsPoints = 0x3'0000, kLastPixel = 0x8'0000;
constexpr unsigned kWidthAt = 28;
constexpr std::uint32_t kUnnamedFront = 0x400;      // a bit of it that nothing sets
constexpr std::uint32_t kBiasKnown = 0x03FF'0FFF;   // of the bias word: an index, then units and slope
constexpr std::uint32_t kNoViewport = 0x1'0000;     // of the cull word: the vertices are on the screen already
constexpr std::uint32_t kCullKnown = 0x3 | 0x8000 | kNoViewport;  // which side is culled, and the least w
constexpr std::uint32_t kNoOutputs = 0x00FF'E000;   // no vertex has these
constexpr std::uint32_t kClipKnown[2] = {0xC0FF'00FF, 0x00FF'00FF};

// The registers that the driver sets for the tiler with every command, as it always does.
constexpr unsigned kPrimitiveControl = 7, kTilerControl = 147, kCutControl = 149, kTileSampling = 158, kRedirect = 161;
constexpr std::uint32_t kPrimitives = 0x0400'0000, kTilerKnown = 0x02C8'0000, kCutting = 0xA2, kTileSamples = 0x3586'37BD;
// The words of the details that have one value in all that the library sends.
constexpr struct {
    unsigned at;
    std::uint32_t value, loose;  // bits that may be set
} kAlways[] = {{6, 0x80, 0},                                // the pixel back end
               {7, 0, 0x100},                               // of a picture that is drawn in parts
               {9, 0xE9, 0},                                // the bias of a whole scene
               {21, 0x1E3C'E508, 0}, {22, 0x1E3C'E508, 0},  // what counts as standing on edge
               {35, 0x188, 0},       {38, 0x10, 0}};

constexpr unsigned kLanes = UsseMachine::kLanes, kTile = Renderer::kTile;
constexpr int kFine = 16;             // steps of a pixel that a corner is moved to
constexpr int kInPoint = 64;          // as a vertex's value: across the point that the pixel is in, and one more down it
constexpr float kGuard = 8192.0f;     // corners further out than this are cut off first
constexpr float kMostPoint = 511.0f;  // the widest point that there is

std::string hex(std::uint32_t v) {
    char text[16];
    std::snprintf(text, sizeof text, "0x%08x", static_cast<unsigned>(v));
    return text;
}

unsigned samples_of(std::uint32_t word) {
    if (word && word != kTwoSamples && word != kFourSamples)
        throw GpuUnknown("a picture with " + hex(word) + " for its samples");
    return !word ? 1 : word == kTwoSamples ? 2 : 4;
}

// Which of the counters of visible samples a primitive has
std::uint32_t counter_of(std::uint32_t front, std::uint32_t bias) { return (front >> 12 & 3) << 12 | (bias & 0xFFF); }
}  // namespace

// What a draw's pixels need, all of it the same for each of them.
struct Renderer::Shading {
    struct Input {
        int value = -1;             // where among a vertex's floats it starts, or -1; 0 is the pixel's place on the screen, kInPoint that in a point
        unsigned channels = 0;      // that are wanted of it
        unsigned given = 0;         // that there are
        UsseFormat format = UsseFormat::F32;  // and how: bytes, 16-bit or 32-bit floats
        const Texture* texture = nullptr;
        int place = -1;             // of the texture; -1: the pixel's own place on the screen
        unsigned divisor = 0;       // of its coordinates: which of them they are divided by, if any
        bool cube = false;
        bool value_inside = false, place_inside = false;  // never taken outside of the triangle ("centroid")
        bool own = false;           // no texture but what the picture's own surface has at the pixel's place
        Texture::As as = Texture::As::Stored;
        Texture::Share share;       // of the texel that is wanted
        unsigned registers = 0;     // that it takes
    };
    bool shades = true;
    bool late = false;          // the program says which pixels stay, or how deep they are
    bool needs_there = true;    // what it gives depends on the colour that is there
    bool plain = false;         // it gives one colour, or none, whatever comes in
    bool reads_memory = false;
    std::shared_ptr<const UsseProgram> program;
    std::uint64_t number = 0;   // of the program with these uniforms
    bool sprites = false;       // one of the inputs is the place in a point
    bool inside = false;        // one of them is not to be taken outside of the triangle
    bool own = false;           // one of the inputs is
    bool as_it_was = false;     // and is all that comes out: the program changes nothing
    bool pieces = false;        // its pixels look at their neighbours (after the textures are there)
    std::uint64_t look = 0;     // the same for all that give the same colours at the same place
    UsseMachine::Uniforms uniforms{};
    std::vector<const Texture*> textures;
    std::vector<Input> inputs;

    PictureTime::Draw time(const Draw& draw, bool opaque) const {
        PictureTime::Draw out{.pixels = draw.pixels, .shapes = draw.seen, .instructions = static_cast<std::uint32_t>(program->instructions.size()), .asked = !textures.empty(), .late = late, .opaque = opaque};
        const auto reads = [&](const Texture* from) {
            const double all = double{1} * from->width * from->height;
            out.textures++;
            if (all > 0)
                out.texels += std::min(draw.pixels, all) * static_cast<double>(from->stored) / all;
        };
        for (const Texture* texture : textures)
            reads(texture);
        for (const Input& input : inputs)
            if (input.texture)
                reads(input.texture);
        return out;
    }
};

struct Renderer::Triangle {
    std::uint32_t front, stencil;   // of the face that is seen
    std::uint32_t index;            // of its visibility counter, the low bits
    const Shading* shading;
    int x[3], y[3];                 // in steps of a sixteenth of a pixel, clockwise
    int left, top, right, bottom;   // pixels, the last ones included
    bool flat;                      // the same w everywhere, a power of two
    // A line has two sides: from the first corner to the second, and beside it one through the
    // third that runs back. It has the samples between those from the first corner's column on,
    // or its line if it is one that stands, up to that of the second, which has none.
    enum Kind : std::uint8_t { Filled, Lying, Standing } kind;
    std::pair<int, int> ends(int sample) const {  // the first and the last pixel along it that have their sample there
        const int* const at = kind == Standing ? y : x;
        return {(at[0] - sample + kFine - 1) >> 4, (at[1] - sample - 1) >> 4};
    }
    Between between;                // the corners that these have their values at:
    float w[3];                     // 1 / w
    std::size_t values;             // in the picture's: the same three for whatever is interpolated, over w
    unsigned held;                  // how many those are in all; the last six of a point tell the place in it, if anything asks
    DepthPlane depth;
};

struct Renderer::Picture {
    unsigned width, height;
    unsigned words = 1;             // of the output registers that make one pixel
    unsigned samples = 1;           // of a pixel
    bool every = false;             // memory gets all of those, not their mean
    // How much finer than the pixels the samples lie
    unsigned fine_x() const { return samples == 4 ? 2 : 1; }
    unsigned fine_y() const { return samples > 1 ? 2 : 1; }
    std::array<int, 4> sample_x{}, sample_y{};  // where they are, in sixteenths of the pixel
    float depth = 1;
    std::uint32_t stencil = 0;
    bool mask = true;               // where nothing says otherwise
    bool masked = false;            // some pixel may be masked
    ColourSurface colour;
    DepthSurface surface;
    Addr directory = 0;
    bool reads_memory = false;
    std::atomic<std::uint32_t>* counts = nullptr;  // of visible samples
    Shading background;
    std::vector<Shading> shadings;
    std::vector<Triangle> triangles;
    std::vector<float> values;
    // The triangles of each tile, in order: those of tile n from starts[n] up to starts[n + 1]
    std::vector<std::uint32_t> binned, starts;
    std::uint64_t number = 0;  // greater from one to the next
    std::uint64_t look = 0;    // the same for pictures that are alike but for their background and triangles
    bool repeats = false;      // a tile can be told by what it is drawn from, and leaves nothing but colours
};

// A picture, and all that it needs until it is drawn.
struct Renderer::Job {
    Picture picture;
    Shading none;  // for what only changes the mask or the depth
    struct Counter {
        std::uint8_t* at = nullptr;  // nullptr: there is no memory
        std::uint32_t address = 0;
        bool used = false, set = false;  // set to 1 rather than added to
    };
    std::vector<std::atomic<std::uint32_t>> counts;
    std::vector<Counter> counters;
    std::vector<Draw> draws;
    struct Shaded {
        const Shading* shading = nullptr;
        std::exception_ptr failure;  // which only matters if one of its triangles is seen
    };
    std::vector<Shaded> shaded;  // for each draw
    TextureCache::Later later;
    std::vector<std::shared_ptr<const Texture>> textures;

    // While it is drawn apart
    std::uint64_t number = 0;
    bool quick = false, begun = false, done = false;
    std::vector<std::uint8_t*> places, closed;  // pages that it changes, and with those that it reads
    std::vector<const Texture*> loads;          // textures that it changes
    std::vector<std::uint64_t> after;           // the pictures that have to be drawn first

    bool follows(const Job& other) const {
        const auto share = [](const std::vector<std::uint8_t*>& a, const std::vector<std::uint8_t*>& b) {
            for (auto x = a.begin(), y = b.begin(); x != a.end() && y != b.end();)
                if (*x == *y)
                    return true;
                else
                    ++(*x < *y ? x : y);
            return false;
        };
        const auto changes = [](const Job& one, const Job& of) {
            return std::any_of(one.loads.begin(), one.loads.end(), [&](const Texture* t) {
                return std::any_of(of.textures.begin(), of.textures.end(), [&](const auto& has) { return has.get() == t; });
            });
        };
        // Whoever has a texture that one before it still has to load has to load it too (TextureCache::get).
        return share(places, other.closed) || share(closed, other.places) || changes(*this, other);
    }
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
        void eights(Work&& work) const {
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
    std::optional<GpuView> view;  // for programs that read memory
    std::array<Sample, kSamples> sample;
    std::array<Covered, kSamples> covered;
    std::array<Covered, kSamples> shape;  // the same before the program takes any away, where an input is to be taken inside
    std::array<int, kSamples> sample_x, sample_y;  // of the picture
    Group group;           // that the program ran for last
    std::uint32_t inside[kSamples][kTile];  // of the triangle at hand, line by line
    float texels[4][kLanes];
    unsigned words = 1;    // of a pixel
    unsigned samples = 1;  // that are used
    const float* values = nullptr;  // of the picture's triangles
    TilePlane w;                    // of the triangle at hand in this tile, and all of its values
    std::vector<TilePlane> planes;
    const ColourSurface* surface = nullptr;

    // The pixels of these lines, an even one to an odd one, where they are covered. The pixels of
    // a triangle do not lie over each other, so those of all lines can be done together. after is
    // called for a sample of the group each time the program has run for it, and may take pixels away.
    template <typename After>
    void shade(const Shading& shading, const Triangle* triangle, unsigned x, unsigned y, unsigned first, unsigned last, After&& after);
    // Calls work() with one group after the other of the pixels whose bits are set.
    template <typename Bits, typename Work>
    void groups(const Shading& shading, unsigned first, unsigned last, Bits&& bits, Work&& work);
    // The colours that they get where those of one sample are there
    void run(const Shading& shading, const Triangle* triangle, unsigned x, unsigned y, const Sample& there);
    bool same_in_all(unsigned line) const;  // this line and the next

    // All that the colours of a tile follow from, once its background is there. False if it is
    // too much to be worth it, or if more than colours comes of it.
    bool describe(const Picture& picture, std::size_t tile);
    std::vector<std::uint32_t> key;
};

// How many values the kinds of texture coordinates have: all vertex programs of the 3.65
// firmware agree on it, and have only these.
unsigned coordinate_values(unsigned kind) {
    switch (kind) {
    case 1:
        return 2;
    case 3:
        return 3;
    case 7:
        return 4;
    default:
        throw GpuUnknown("texture coordinates of kind " + std::to_string(kind));
    }
}

struct Renderer::Hand {
    explicit Hand(unsigned count) : workers(count) {
        for (unsigned n = 0; n < workers.count(); n++)
            tiles.push_back(std::make_unique<Tile>());
    }
    Workers workers;
    std::vector<std::unique_ptr<Tile>> tiles;  // one for each worker
    // Room for the lists of the next picture
    std::vector<Triangle> triangles;
    std::vector<float> values;
    std::vector<std::uint32_t> binned, starts;
    // Of set_up: the values of corners, and where those that are left and kept start; which sides
    // of the triangle each corner lies on (bit n is the one across from corner n); and a
    // triangle's corners, when its sides or corners are drawn.
    std::vector<float> corners;
    std::vector<std::size_t> corners_left, corners_kept;
    std::vector<std::uint8_t> sides_of;
    std::vector<float> values_from;
};

struct Renderer::Corners {
    UsseMachine machine;
    std::optional<GpuView> view;  // of the geometry at hand
};

Renderer::Renderer(Bus& bus, unsigned workers) : bus_(bus) {
    constexpr unsigned kMost = 24;
    hands_ = {std::make_unique<Hand>(workers ? workers : std::clamp(std::thread::hardware_concurrency() * 3 / 4, 1u, kMost)), std::make_unique<Hand>(1)};
    corner_workers_ = std::make_unique<Workers>(workers ? workers : std::clamp(std::thread::hardware_concurrency() / 4, 1u, 8u));
    for (unsigned n = 0; n < corner_workers_->count(); n++)
        corner_machines_.push_back(std::make_unique<Corners>());
    textures_.wait = [this](std::uint64_t picture) { wait_for(std::min(picture, handed_)); };
}
Renderer::~Renderer() {
    {
        const std::lock_guard lock(mutex_);
        stop_ = true;
    }
    more_.notify_all();
    for (std::thread& artist : artists_)
        if (artist.joinable())
            artist.join();  // once all is drawn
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

void Renderer::state_block(GpuView& memory, State& state, std::uint32_t at, unsigned count) {
    // A word that says what follows, then those words.
    constexpr unsigned kMost = 25;
    if (!count || count > kMost)
        throw GpuUnknown("a state block of " + std::to_string(count) + " words");
    std::array<std::uint32_t, kMost> words{};
    memory.read(at, words.data(), count * 4);
    const std::uint32_t what = words[0];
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
    if (what >> 6 & 1)
        for (std::uint32_t& w : state.shader)
            w = next();
    if (what >> 7 & 1)
        for (std::uint32_t& w : state.clip)
            w = next();
    if (what >> 8 & 1)
        for (float& v : state.viewport)
            v = std::bit_cast<float>(next());
    std::uint32_t none = 0;  // the two words that the library keeps at 0
    take(9, none);
    take(10, state.outputs);
    if (what >> 11 & 1)
        state.least_w = std::bit_cast<float>(next());
    take(12, state.cull);
    take(13, none);
    take(14, state.coordinates);
    take(15, state.halves);
    if (state.halves >> 10 || what >> 16 || none || state.coordinates >> 30 || (state.clip[0] & ~kClipKnown[0]) || (state.clip[1] & ~kClipKnown[1]))
        throw GpuUnknown("state " + hex(what) + " with " + hex(state.halves) + " " + hex(none) + " " + hex(state.clip[0]) + " " + hex(state.clip[1]));
}

void Renderer::run_once(GpuView& memory, const CodeBases& bases, std::uint32_t shader, UsseMachine::Uniforms& uniforms) {
    const ProgramCache::Known known = programs_.get(memory, bases, shader, true);
    const UsseProgram& program = *known.program;
    if (program.textures)
        throw GpuUnknown("a texture that is read once for all pixels");
    corner_machines_[0]->machine.run(program, uniforms, {}, 1, &memory, false);
}

std::vector<const Texture*> Renderer::textures_of(GpuView& memory, const UsseProgram& program, const UsseMachine::Uniforms& uniforms,
                                                  TextureCache::Later* later) {
    std::vector<const Texture*> out;
    for (const UsseInstruction& op : program.instructions)
        if (op.operation == UsseInstruction::Operation::Texture) {
            TextureWords texture;
            std::copy_n(&uniforms[op.source[1].reg], 4, texture.begin());
            out.push_back(&textures_.get(memory, texture, later));
        }
    return out;
}

std::uint64_t Renderer::geometry(Addr directory, const Command& command, const CodeBases& bases) {
    Target& target = targets_[{directory, command[kTarget]}];
    if (command[kFlags] & kFirst)
        target = {};
    target.screen = command[kScreen];
    target.samples = command[kSamples];
    target.places = command[kPlaces];
    textures_.next_scene();      // what it reads may have changed since the last picture
    textures_.conversions = {};  // which come with the picture
    if (command[kPrimitiveControl] != kPrimitives || (command[kTilerControl] & ~kTilerKnown) || command[kCutControl] != kCutting ||
        command[kTileSampling] != kTileSamples || command[kTileSampling + 1] != kTileSamples || command[kRedirect] || command[kRedirect + 1])
        throw GpuUnknown("a tiler set up with " + hex(command[kPrimitiveControl]) + " " + hex(command[kTilerControl]) + " " + hex(command[kCutControl]) + " " +
                         hex(command[kTileSampling]) + " " + hex(command[kRedirect]));
    GpuView memory(bus_, directory);
    for (const auto& corners : corner_machines_)
        corners->view.reset();
    std::uint32_t at = command[kStream];
    const unsigned width = (command[kScreen] & 0xFFF) + 1, height = (command[kScreen] >> 12 & 0xFFF) + 1;
    GeometryTime time;
    bool changed = false;
    constexpr unsigned kLongest = 1'000'000;
    for (unsigned n = 0; n < kLongest; n++) {
        const std::uint32_t word = memory.word(at);
        if (word == 0xC000'0000)
            return time.clocks(width, height, samples_of(command[kSamples]));
        switch (word >> 28) {
        case 0x0:
        case 0x1:
        case 0x2:
        case 0x3:  // go on elsewhere
            at = word << 2;
            break;
        case 0x4:
        case 0x6: {  // run a program that sets something up
            const std::uint32_t how = memory.word(at + 4);
            const PdsProgram program = read_pds(memory, (word & 0x0FFF'FFFF) << 4, how >> 27);
            if ((how & 0xF000) == 0x2000) {
                for (const PdsLoad& load : program.loads)
                    state_block(memory, target.state, load.at, load.words);
            } else if ((how & 0xF000) == 0xE000) {
                for (const PdsLoad& load : program.loads)
                    memory.read(load.at, &target.uniforms[load.reg], std::min(load.words, UsseMachine::kRegisters - load.reg) * 4);
                if (program.has_shader)
                    run_once(memory, bases, program.shader, target.uniforms);
            } else {
                throw GpuUnknown("a state command " + hex(how));
            }
            changed = true;
            at += 8;
            break;
        }
        case 0x8:
        case 0x9:
        case 0xA:
        case 0xB: {
            GeometryTime::Draw work{.changed = std::exchange(changed, false)};
            draw(memory, bases, target, memory.words<6>(at), work);
            measure(target.draws.back(), width, height);
            work.tiles = target.draws.back().tiles;
            time.draw(work);
            at += 24;
            break;
        }
        default:
            throw GpuUnknown("a geometry command " + hex(word));
        }
    }
    throw GpuUnknown("a geometry stream without an end");
}

void Renderer::draw(GpuView& memory, const CodeBases& bases, Target& target, const std::array<std::uint32_t, 6>& words, GeometryTime::Draw& work) {
    enum Shape { Triangles = 0, Lines = 1, Points = 2, Strip = 3, Fan = 4 };
    const unsigned shape = words[0] >> 26 & 15, count = words[0] & 0x3F'FFFF;
    const State& state = target.state;
    // The same few indices again and again: a copy of the shape each time
    const unsigned each = words[3] ? words[3] : count;
    if (shape > Fan || (words[2] & 0x0EFF'FFFF))
        throw GpuUnknown("a primitive " + hex(words[0]) + " " + hex(words[2]) + " " + hex(words[3]));
    // A point's size comes last, and only points have a use for it.
    const bool sized = state.outputs & 0x100;
    const bool two_sided = state.front & kTwoSided;
    // Lines and points have polygon modes of their own, triangles are filled or drawn as lines or
    // points by others.
    const auto fits = [&](std::uint32_t front) {
        const std::uint32_t mode = front & kLines;
        return !(front & kUnnamedFront) && (shape == Lines ? mode == kAsLines : shape == Points ? mode == kAsPoints || mode == kPlaceUp || mode == kPlaceDown : !mode || mode == kSidesAsLines || mode == kCornersAsPoints);
    };
    const bool any_side = shape == Lines || shape == Points;  // which have none, whatever the state says
    if (!fits(state.front) || (two_sided && !any_side && !fits(state.back[0])) || (shape == Points && !sized) ||
        (state.outputs & (kNoOutputs | 0x2FF)) || (state.cull & ~kCullKnown) || (state.bias & ~kBiasKnown) ||
        (two_sided && (state.back[1] & ~kBiasKnown)))
        throw GpuUnknown("a primitive with " + hex(state.front) + ", " + hex(state.bias) + ", " + hex(state.outputs) + " and " + hex(state.cull));

    Draw& draw = target.draws.emplace_back();
    draw.state = state;
    draw.ends = shape == Lines ? 2 : shape == Points ? 1 : 3;
    draw.stride = 4 + (state.outputs & 0x800 ? 4 : 0) + (state.outputs & 0x400 ? 4 : 0);
    std::vector<unsigned> halves;  // the values that are kept as 16-bit floats
    for (unsigned n = 0; n < 10; n++)
        if (const unsigned kind = state.coordinates >> (3 * n) & 7)
            for (const unsigned end = draw.stride + coordinate_values(kind); draw.stride < end; draw.stride++)
                if (state.halves >> n & 1)
                    halves.push_back(draw.stride);
    draw.size_at = draw.stride;
    draw.stride += sized ? 1 : 0;
    if (draw.stride > state.outputs >> 24)
        throw GpuUnknown("a vertex of " + std::to_string(state.outputs >> 24) + " values that should be " + std::to_string(draw.stride));

    // Each vertex once, in the order in which they come up.
    const bool wide = words[2] >> 24 & 1;  // 32 bits each, of which 24 count
    std::vector<std::uint8_t> raw(std::size_t{std::min(count, each)} * (wide ? 4 : 2));
    memory.read(words[1], raw.data(), raw.size());
    struct Number {
        std::uint32_t vertex, copy;
    };
    // For each number one more than the place of its vertex, or 0. Those of the copies before are
    // not above where the copy at hand began.
    known_.clear();
    std::vector<Number> numbers;
    std::vector<std::uint32_t> order(count);
    std::uint32_t began = 0;
    for (unsigned all = 0; all < count; all++) {
        const unsigned n = all % each;
        const Number number{wide ? static_cast<std::uint32_t>(raw[4 * n]) | raw[4 * n + 1] << 8 | raw[4 * n + 2] << 16
                                 : static_cast<std::uint32_t>(raw[2 * n] | raw[2 * n + 1] << 8), all / each};
        if (n == 0)
            began = static_cast<std::uint32_t>(numbers.size());
        if (number.vertex >= known_.size())
            known_.resize(number.vertex + 1);
        std::uint32_t& found = known_[number.vertex];  // one more than its place
        if (found <= began) {
            numbers.push_back(number);
            found = static_cast<std::uint32_t>(numbers.size());
        }
        order[all] = found - 1;
    }

    const PdsProgram fetch = read_pds(memory, (words[4] & 0x0FFF'FFFF) << 4, words[5] & 0xFF);
    if (!fetch.has_shader || !fetch.inputs.empty())
        throw GpuUnknown("a vertex program that does not start one");
    const ProgramCache::Known known = programs_.get(memory, bases, fetch.shader, false);
    const UsseProgram& program = *known.program;
    const std::vector<const Texture*> textures = textures_of(memory, program, target.uniforms, nullptr);
    draw.vertices.resize(numbers.size() * draw.stride);
    // Registers that nothing is loaded into are 0, whoever had the machine before.
    std::array<bool, UsseMachine::kRegisters> loaded{};
    for (const PdsLoad& load : fetch.loads) {
        if (load.reg + load.words > UsseMachine::kRegisters)
            throw GpuUnknown("a vertex with too many registers");
        std::fill_n(loaded.begin() + load.reg, load.words, true);
    }
    const auto group = [&](unsigned worker, std::size_t number) {
        Corners& corners = *corner_machines_[worker];
        if (!corners.view)
            corners.view.emplace(bus_, memory.directory());
        GpuView& view = *corners.view;
        UsseMachine& machine = corners.machine;
        const std::size_t first = number * kLanes;
        const unsigned lanes = static_cast<unsigned>(std::min<std::size_t>(kLanes, numbers.size() - first));
        for (std::size_t r = 0; r < program.primaries; r++)
            if (!loaded[r])
                machine.primary[r].fill(0);
        for (unsigned v = 0; v < draw.stride; v++)
            machine.output[v].fill(0);
        std::array<std::uint32_t, UsseMachine::kRegisters> words;
        for (const PdsLoad& load : fetch.loads)
            for (unsigned lane = 0; lane < lanes; lane++) {
                const Number& of = numbers[first + lane];
                view.read(load.at + (load.by_copy ? of.copy : of.vertex) * load.stride, words.data(), load.words * 4);
                for (unsigned w = 0; w < load.words; w++)
                    machine.primary[load.reg + w][lane] = words[w];
            }
        machine.run(program, target.uniforms, textures, lanes, &view, false);
        for (unsigned lane = 0; lane < lanes; lane++) {
            float* const to = &draw.vertices[(first + lane) * draw.stride];
            for (unsigned v = 0; v < draw.stride; v++)
                to[v] = std::bit_cast<float>(machine.output[v][lane]);
            for (const unsigned v : halves)
                to[v] = from_half(to_half(to[v]));
        }
    };
    constexpr std::size_t kFew = 4;  // groups that are done before another thread is awake
    const std::size_t groups = (numbers.size() + kLanes - 1) / kLanes;
    if (groups > kFew)
        corner_workers_->run(groups, group);
    else
        for (std::size_t n = 0; n < groups; n++)
            group(0, n);

    for (unsigned first = 0; first < count; first += each)  // each copy is a shape of its own
        if (shape == Points) {
            draw.corners.insert(draw.corners.end(), order.begin() + first, order.begin() + first + std::min(each, count - first));
        } else if (shape == Lines) {
            for (unsigned n = 0; n + 1 < std::min(each, count - first); n += 2)
                draw.corners.insert(draw.corners.end(), {order[first + n], order[first + n + 1]});
        } else {
            for (unsigned n = 0; n + 2 < std::min(each, count - first); n += shape == Triangles ? 3 : 1) {
                const unsigned turned = shape == Strip && (n & 1);  // every second one of a strip runs the other way
                draw.corners.push_back(order[first + (shape == Fan ? 0 : n + turned)]);
                draw.corners.push_back(order[first + (shape == Fan ? n + 1 : n + 1 - turned)]);
                draw.corners.push_back(order[first + n + 2]);
            }
        }
    work.shapes = static_cast<std::uint32_t>(draw.corners.size() / draw.ends);
    work.vertices = vertices_fetched(order);
    work.instructions = static_cast<std::uint32_t>(program.instructions.size());
}

// Without cutting anything: a triangle has as much of its area in the picture as the box round it,
// and one that is partly behind the eye covers half of the picture.
void Renderer::measure(Draw& draw, unsigned width, unsigned height) {
    const State& state = draw.state;
    const bool placed = state.cull & kNoViewport;
    const std::uint32_t culled = placed ? 0 : state.cull & 3, front = state.front;
    const float w = static_cast<float>(width), h = static_cast<float>(height), wide = static_cast<float>((front >> kWidthAt) + 1);
    constexpr float kBehind = -1e9f, kFar = 1e6f;
    places_.clear();
    for (std::size_t n = 0; n < draw.vertices.size(); n += draw.stride) {
        const float* const v = &draw.vertices[n];
        std::array<float, 2>& to = places_.emplace_back(std::array{kBehind, kBehind});
        if (!(v[3] > 1e-6f))
            continue;
        const std::array<float, 2> at = placed ? std::array{v[0], v[1]} : std::array{v[0] / v[3] * state.viewport[1] + state.viewport[0], v[1] / v[3] * state.viewport[3] + state.viewport[2]};
        if (std::isfinite(at[0]) && std::isfinite(at[1]))
            to = {std::clamp(at[0], -kFar, kFar), std::clamp(at[1], -kFar, kFar)};
    }
    const auto tiles = [](float from, float to) { return std::ceil(to / kTile) - std::floor(from / kTile); };
    for (std::size_t n = 0; n + draw.ends <= draw.corners.size(); n += draw.ends) {
        std::array<std::array<float, 2>, 3> c;
        unsigned behind = 0;
        for (unsigned k = 0; k < 3; k++) {
            c[k] = places_[draw.corners[n + std::min(k, draw.ends - 1)]];
            behind += c[k][0] == kBehind;
        }
        if (behind) {
            if (behind < 3) {
                draw.seen++;
                draw.pixels += 0.5 * w * h;
                draw.tiles += 0.5 * tiles(0, w) * tiles(0, h);
            }
            continue;
        }
        const double area = (double{c[1][0]} - c[0][0]) * (double{c[2][1]} - c[0][1]) - (double{c[2][0]} - c[0][0]) * (double{c[1][1]} - c[0][1]);
        if (draw.ends == 3 && (area == 0 || (culled == 1 && area > 0) || (culled == 2 && area < 0)))
            continue;
        float left = std::min(std::min(c[0][0], c[1][0]), c[2][0]), right = std::max(std::max(c[0][0], c[1][0]), c[2][0]);
        float top = std::min(std::min(c[0][1], c[1][1]), c[2][1]), bottom = std::max(std::max(c[0][1], c[1][1]), c[2][1]);
        double pixels = std::abs(area) / 2;
        if (draw.ends == 2) {
            pixels = double{std::max(right - left, bottom - top)} * wide;
        } else if (draw.ends == 1) {
            const float given = draw.vertices[std::size_t{draw.corners[n]} * draw.stride + draw.size_at];
            const float size = given > 1.0f ? std::min(given, kMostPoint) : 1.0f;
            left -= size / 2, right += size / 2, top -= size / 2, bottom += size / 2;
            pixels = double{size} * size;
        } else if (front & kLines) {
            pixels = double{(right - left) + (bottom - top)} * 1.5 * wide;
        }
        if (right <= 0 || left >= w || bottom <= 0 || top >= h)
            continue;
        const float in_left = std::max(left, 0.0f), in_right = std::min(right, w), in_top = std::max(top, 0.0f), in_bottom = std::min(bottom, h);
        const double box = (double{right} - left) * (double{bottom} - top), inside = (double{in_right} - in_left) * (double{in_bottom} - in_top);
        draw.seen++;
        draw.pixels += box > 0 ? pixels * inside / box : pixels;
        const double across = std::max(tiles(in_left, in_right), 1.0f), down = std::max(tiles(in_top, in_bottom), 1.0f);
        draw.tiles += across == 1 || down == 1 ? across * down : (across * down + across + down) / 2;
    }
}

Renderer::Shading Renderer::shading(GpuView& memory, const CodeBases& bases, const std::array<std::uint32_t, 3>& words, const State* of,
                                     TextureCache::Later& later, const Picture* own) {
    Shading out;
    const auto place = [&](unsigned word, std::uint32_t top) { return (words[word] & 0x07FF'FFFF) << 4 | (words[1] & top ? 0x8000'0000 : 0); };
    const PdsProgram once = read_pds(memory, place(0, 0x4000), words[0] >> 27);
    for (const PdsLoad& load : once.loads)
        memory.read(load.at, &out.uniforms[load.reg], std::min(load.words, UsseMachine::kRegisters - load.reg) * 4);
    if (once.has_shader)
        run_once(memory, bases, once.shader, out.uniforms);

    const PdsProgram fetch = read_pds(memory, place(2, 0x2000), words[2] >> 27);
    if (!fetch.has_shader || !fetch.loads.empty())
        throw GpuUnknown("a pixel program that does not start one");
    const ProgramCache::Known known = programs_.settled(programs_.get(memory, bases, fetch.shader, false), out.uniforms, corner_machines_[0]->machine);
    out.program = known.program;
    out.number = known.number;
    out.textures = textures_of(memory, *out.program, out.uniforms, &later);
    for (const UsseInstruction& op : out.program->instructions) {
        out.late |= op.operation == UsseInstruction::Operation::Kill || op.operation == UsseInstruction::Operation::Depth;
        out.reads_memory |= op.operation == UsseInstruction::Operation::Load;
    }

    // Where a vertex has the n-th of its texture coordinates, or its colours.
    const auto varying = [&](std::uint32_t which, int& at, unsigned& given) {
        const std::uint32_t outputs = of ? of->outputs : 0, coordinates = of ? of->coordinates : 0;
        int from = 4;
        if (which == 0xA || which == 0xB) {
            if (!(outputs & (which == 0xA ? 0x800 : 0x400)))
                throw GpuUnknown("a colour that no vertex has");
            at = from + (which == 0xB && (outputs & 0x800) ? 4 : 0);
            given = 4;
            return;
        }
        from += (outputs & 0x800 ? 4 : 0) + (outputs & 0x400 ? 4 : 0);
        std::uint32_t n = 0;
        for (unsigned c = 0; c < 10; c++)
            if (const unsigned kind = coordinates >> (3 * c) & 7) {
                given = coordinate_values(kind);
                at = from;
                if (n++ == which)
                    return;
                from += static_cast<int>(given);
            }
        throw GpuUnknown("texture coordinates that no vertex has: " + std::to_string(which));
    };
    for (const PdsInput& input : fetch.inputs) {
        const std::uint32_t it = input.iterator;
        Shading::Input i;
        const bool whole_screen = it == 0xF800 && input.textured;
        if (!whole_screen) {
            // Two bits only say that nothing follows: 25 no value, 11 no texture.
            const std::uint32_t value = it >> 12 & 15, sampled = it & 15, top = it >> 16;
            const bool iterated = value != 15, colour = value == 0xA || value == 0xB;
            // How the texture's coordinates are taken: 1 as they are, 2 divided by the fourth, 3 as a direction.
            const std::uint32_t taken = it >> 8 & 3;
            // Instead of the first texture coordinates of the vertices the place in a point
            const bool value_in_point = top & 0x4000, texel_in_point = it & 0x400;
            if (input.textured != (sampled != 15) || (it & 0xE0) || input.textured != (taken != 0) || (iterated ? (top & 0x8D2E) != 0x0C00 : top != 0) ||
                (value_in_point && (value || (it >> 22 & 3) > 1)) || (texel_in_point && (sampled || taken != 1)))
                throw GpuUnknown("an interpolation " + hex(it));
            out.sprites |= value_in_point || texel_in_point;
            i.value_inside = top & 1;
            i.place_inside = it & 0x10;
            out.inside |= i.value_inside || i.place_inside;
            if (iterated) {
                i.channels = (it >> 22 & 3) + 1;
                const std::uint32_t how = top >> 4 & 0x301;
                if (how == 0x200)
                    i.format = UsseFormat::F16;
                else if (how == (colour ? 1u : 0u))
                    i.format = UsseFormat::F32;
                else if (how == 0 && colour)
                    i.format = UsseFormat::U8;
                else
                    throw GpuUnknown("an interpolation " + hex(it));
                if (value == 0xD) {
                    if (i.channels > 2)
                        throw GpuUnknown("the depth of a pixel for its program");
                    i.value = 0;
                    i.given = 2;
                } else if (value_in_point) {
                    i.value = kInPoint;
                    i.given = 2;
                } else {
                    varying(value, i.value, i.given);
                }
                const unsigned registers = i.format == UsseFormat::F32 ? i.channels : i.format == UsseFormat::F16 ? (i.channels + 1) / 2 : 1;
                if (registers != input.value_registers)
                    throw GpuUnknown("an interpolation " + hex(it) + " for " + std::to_string(input.value_registers) + " registers");
            }
            if (input.textured) {
                unsigned given = 2;
                if (texel_in_point)
                    i.place = kInPoint;
                else
                    varying(sampled, i.place, given);
                i.cube = taken == 3;
                i.divisor = taken == 2 ? 3 : 0;
                if ((taken == 2 && given != 4) || (taken == 3 && given < 3))
                    throw GpuUnknown("an interpolation " + hex(it) + " of " + std::to_string(given) + " coordinates");
            }
        }
        // The usual background: what the target held. Nothing else touches a tile's pixels before
        // it reads them, so they are read from where they lie.
        if (whole_screen && own && input.format == 0 && input.texture_registers)
            if (const auto lies = plain_pixels(input.texture))
                i.own = own->colour.lies_at(lies->at, lies->stride, lies->width, lies->height) && own->width == lies->width && own->height == lies->height;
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
            while (whole_screen && i.as != Texture::As::Stored && i.share.count > 1 && i.texture->registers(i.as, i.share.count) > i.registers)
                i.share.count--;
            if (i.texture->registers(i.as, i.share.count) > i.registers)
                throw GpuUnknown("a texture of format " + std::to_string(input.format) + " for " + std::to_string(input.texture_registers) + " registers");
        }
        out.inputs.push_back(i);
    }
    const auto& results = out.program->results;
    out.needs_there = results[0].needs_there || results[1].needs_there;
    out.plain = out.inputs.empty() && out.program->direct && out.program->steps.empty() && (results[0].same || results[0].untouched) && (results[1].same || results[1].untouched);
    const UsseMachine& machine = corner_machines_[0]->machine;
    out.as_it_was = out.own && out.inputs.size() == 1 && out.program->direct && out.program->steps.empty() && !results[0].same && !results[0].untouched &&
                    machine.result(*out.program, 0) == machine.primary[0].data();
    return out;
}

void Renderer::set_up(const Draw& draw, unsigned number, Picture& picture, Hand& hand) {
    // What lies behind the eye or far outside is cut off before the corners get their places.
    const State& state = draw.state;
    const unsigned stride = draw.stride;
    const auto& vp = state.viewport;
    std::vector<float>& places = hand.corners;  // where all the corners are that there have been
    std::vector<std::size_t>& corners = hand.corners_left;
    places.resize(std::size_t{stride} * draw.ends);
    const bool placed = state.cull & kNoViewport;
    for (unsigned n = 0; n < draw.ends; n++) {
        const float* const v = &draw.vertices[std::size_t{draw.corners[draw.ends * number + n]} * stride];
        std::copy_n(v, stride, &places[std::size_t{n} * stride]);
        // On the screen already: not divided by w, which is what the values are to be multiplied by
        if (placed && (!(v[3] > 0) || !(v[0] >= -1024 && v[0] <= 7167 && v[1] >= -1024 && v[1] <= 7167)))
            throw GpuUnknown("a vertex on the screen already, outside the guard band or with a w that is not above 0");
        for (unsigned k = 0; k < 4; k++)
            if (!std::isfinite(v[k]))
                return;
    }
    const float least = state.cull & 0x8000 && state.least_w > 0 ? state.least_w : 1e-6f;
    // A new corner is worked out from the two of the triangle's own that its side runs between, also if
    // that was cut before, and rounded once: so two triangles have the same one on a side they share.
    const auto cut_if = [&](auto&& inside) {
        if (std::none_of(corners.begin(), corners.end(), [&](std::size_t c) { return inside(&places[c]) < 0; }))
            return;
        std::vector<std::size_t>& left = hand.corners_kept;
        left.clear();
        for (std::size_t n = 0; n < corners.size(); n++) {
            const std::size_t a = corners[n], b = corners[(n + 1) % corners.size()];
            const float da = inside(&places[a]), db = inside(&places[b]);
            if (da >= 0)
                left.push_back(a);
            if ((da >= 0) != (db >= 0) && (corners.size() > 2 || !n)) {  // a line does not come back
                const std::size_t c = places.size();
                left.push_back(c);
                places.resize(c + stride);
                const std::uint8_t side = hand.sides_of[a / stride] & hand.sides_of[b / stride];
                hand.sides_of.push_back(side);
                std::size_t from = a, to = b;
                double df = da, dt = db;
                if (std::has_single_bit(side)) {
                    const unsigned across = std::countr_zero(side);
                    const std::size_t p = (across + 1) % 3 * stride, q = (across + 2) % 3 * stride;
                    const float dp = inside(&places[p]), dq = inside(&places[q]);
                    if ((dp >= 0) != (dq >= 0))
                        from = p, to = q, df = dp, dt = dq;
                }
                for (unsigned k = 0; k < stride; k++)
                    places[c + k] = static_cast<float>((places[to + k] * df - places[from + k] * dt) / (df - dt));
            }
        }
        corners.swap(left);
    };
    // What is left of a triangle is drawn as a fan round one of its corners: with its vertices in
    // their order that is where the side from the first to the last was cut, nearest the first; or if
    // it was not, where the one from the first to the second was, nearest the second. The order is
    // that of y by size, before the division by w; of two alike the one above 0 is first, then the
    // one with the lesser x by size.
    const auto turn_fan = [&] {
        std::array<std::size_t, 3> by_y{0, 1, 2};
        const auto key = [&](std::size_t n) {
            const float x = places[n * stride], y = places[n * stride + 1];
            return std::tuple(std::abs(y), y < 0, std::abs(x), x < 0);
        };
        std::stable_sort(by_y.begin(), by_y.end(), [&](std::size_t a, std::size_t b) { return key(a) < key(b); });
        const auto turned = [&](std::size_t across, std::size_t nearest) {
            const float* const from = &places[nearest * stride];
            auto best = corners.end();
            float least_way = 0;
            for (auto at = corners.begin(); at != corners.end(); ++at) {
                if (hand.sides_of[*at / stride] != 1u << across)
                    continue;
                float way = 0;
                for (unsigned k = 0; k < 4; k++)
                    way += std::abs(places[*at + k] - from[k]);
                if (best == corners.end() || way < least_way)
                    best = at, least_way = way;
            }
            if (best == corners.end())
                return false;
            std::rotate(corners.begin(), best, corners.end());
            return true;
        };
        if (!turned(by_y[1], by_y[0]))
            turned(by_y[2], by_y[1]);
    };
    // What is left of the shape between these of the vertices
    const auto cut = [&](std::initializer_list<unsigned> vertices) {
        corners.clear();
        for (const unsigned n : vertices)
            corners.push_back(std::size_t{n} * stride);
        if (placed)  // without the viewport nothing is clipped
            return;
        places.resize(std::size_t{stride} * draw.ends);
        hand.sides_of.assign({6, 5, 3});
        hand.sides_of.resize(draw.ends);
        cut_if([&](const float* c) { return c[3] - c[2]; });
        cut_if([&](const float* c) { return c[3] + c[2]; });
        cut_if([&](const float* c) { return c[3] - least; });
        if (corners.size() > 3)
            turn_fan();
        for (unsigned axis = 0; axis < 2; axis++)
            for (const float edge : {kGuard, -kGuard})
                cut_if([&](const float* c) { return std::copysign(1.0f, edge) * (c[axis] * vp[2 * axis + 1] + c[3] * vp[2 * axis]) + kGuard * c[3]; });
    };

    // Where the viewport puts a corner, and its depth: times 1 / w, which is a float, then the
    // rest in one go
    struct Corner {
        const float* at;
        float over;  // 1 / w
        const float& operator[](unsigned n) const { return at[n]; }
    };
    const auto corner_at = [&](const float* c) { return Corner{c, placed ? c[3] : one_over_w(c[3])}; };
    const auto place_of = [&](const Corner& c, unsigned axis) {
        return placed ? c[axis] : static_cast<float>(static_cast<double>(c[axis]) * c.over * vp[2 * axis + 1] + vp[2 * axis]);
    };
    const auto snapped = [](float at) { return static_cast<int>(std::floor(at * kFine + 0.5f)); };
    const auto on_screen = [&](const Corner& c, unsigned axis) { return snapped(place_of(c, axis)); };
    struct Face {
        std::uint32_t front, bias, stencil;
    };
    const Face front{state.front, state.bias, state.stencil}, back{state.back[0], state.back[1], state.back[2]};
    // Three corners and where on the screen they are, not on one line
    struct Three {
        std::array<Corner, 3> c;
        std::array<int, 3> x, y;
    };
    // A shape that has the words of this face, its values from three corners and its depth from
    // three
    const auto shape_of = [&](const Face& face, const Three& corner, const Three& deep) {
        const auto& [c, x, y] = corner;
        Triangle t{};
        t.front = face.front;
        t.stencil = face.stencil;
        t.index = face.bias & 0xFFF;
        t.between = Between(x, y);
        // A bias: so many of the least steps of each corner's own depth, and so much of the slopes.
        const auto signed_five = [](std::uint32_t v) { return static_cast<int>(v & 31) - static_cast<int>(v & 16) * 2; };
        const int units = signed_five(face.bias >> 16), slopes = signed_five(face.bias >> 21);
        double z[3];
        for (unsigned n = 0; n < 3; n++) {
            t.w[n] = c[n].over;
            z[n] = place_of(deep.c[n], 2);
            if (units)
                z[n] += units * static_cast<double>(std::bit_cast<float>(std::bit_cast<std::uint32_t>(static_cast<float>(z[n])) & 0x7F80'0000)) / (1 << 23);
            z[n] = std::max(z[n], 0.0);
        }
        t.depth = DepthPlane(Between(deep.x, deep.y), z);
        if (slopes)
            t.depth.start += slopes * (std::abs(t.depth.across) + std::abs(t.depth.down));
        int up = 0;
        t.flat = c[0][3] == c[1][3] && c[0][3] == c[2][3] && std::frexp(c[0][3], &up) == 0.5f;
        t.values = picture.values.size();
        t.held = (stride - 4) * 3 + (draw.sprites ? 6 : 0);
        picture.values.resize(t.values + t.held);
        float* const values = picture.values.data() + t.values;
        for (unsigned k = 4; k < stride; k++)
            for (unsigned n = 0; n < 3; n++)
                values[(k - 4) * 3 + n] = t.flat ? c[n][k] : c[n][k] * t.w[n];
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
        t.left = std::max(std::min(std::min(x[0], x[1]), x[2]) >> 4, 0);
        t.top = std::max(std::min(std::min(y[0], y[1]), y[2]) >> 4, 0);
        t.right = std::max(std::max(x[0], x[1]), x[2]) >> 4;
        t.bottom = std::max(std::max(y[0], y[1]), y[2]) >> 4;
        picture.triangles.push_back(t);
    };
    // A line: across the longer of its ways so many pixels as it is wide, with the same values.
    const auto line = [&](const Face& face, const Corner& from, const Corner& to, const Three* values) {
        const std::array<int, 2> a{on_screen(from, 0), on_screen(from, 1)}, b{on_screen(to, 0), on_screen(to, 1)};
        if (a == b)
            return;
        const unsigned along = std::abs(b[0] - a[0]) >= std::abs(b[1] - a[1]) ? 0 : 1, across = 1 - along;
        const bool fills = face.front & kLastPixel, up = b[along] > a[along];
        const int way = up ? 1 : -1;
        // Whether an end is in the diamond round the middle of a pixel, its corners with it:
        // of the pixel whose middle is at the end or was passed last, or is the next to be
        const auto in = [&](const std::array<int, 2>& end, bool next) {
            const int n = up == next ? (end[along] + kFine / 2 - 1) >> 4 : (end[along] - kFine / 2) >> 4;
            const int e = end[along] - n * kFine - kFine / 2, c = (end[across] & (kFine - 1)) - kFine / 2;
            return std::abs(e) + std::abs(c) < kFine / 2 || (std::abs(e) == kFine / 2 && !c) || !e;
        };
        // It is drawn from the pixel in whose diamond it begins up to that in whose diamond it
        // ends, which is left out unless the state says otherwise. For that its ends are half a
        // pixel further back or on, and then it has the pixels whose middle it passes, with one
        // at its lower end but not one at its upper.
        std::array<int, 2> begin = a, end = b;
        const std::int64_t length = std::abs(b[along] - a[along]), rise = std::int64_t{b[across] - a[across]} * kFine / 2;
        const auto move = [&](std::array<int, 2>& place, int sign) {
            const std::int64_t twice = 2 * sign * rise + length, whole = twice / (2 * length);  // the nearest step
            place[along] += sign * way * kFine / 2;
            place[across] += static_cast<int>(whole - (twice < whole * 2 * length));
        };
        if (in(a, false))
            move(begin, -1);
        if (in(b, fills))
            move(end, fills ? 1 : -1);
        // The values are those of the ends, and of a place beside the first with the same. The
        // depth is the same way between the moved ones.
        Three own{{from, to, from}, {a[0], b[0], a[0]}, {a[1], b[1], a[1]}}, deep{own.c, {begin[0], end[0], begin[0]}, {begin[1], end[1], begin[1]}};
        (along ? own.x : own.y)[2] += kFine;
        (along ? deep.x : deep.y)[2] += kFine;
        Triangle t = shape_of(face, values ? *values : own, deep);
        t.kind = along ? Triangle::Standing : Triangle::Lying;
        // Its two sides, with the clock: the upper one to the right, or the right one down
        const std::array<int, 2>&low = up ? begin : end, &high = up ? end : begin;
        const int half = static_cast<int>((face.front >> kWidthAt) + 1) * (kFine / 2), side = along ? half : -half;
        (along ? t.y : t.x)[0] = low[along], (along ? t.y : t.x)[1] = high[along], (along ? t.y : t.x)[2] = low[along];
        (along ? t.x : t.y)[0] = low[across] + side, (along ? t.x : t.y)[1] = high[across] + side, (along ? t.x : t.y)[2] = low[across] - side;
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
        picture.triangles.push_back(t);
    };
    // A square round a corner
    const auto point = [&](const Face& face, const Corner& c, float size, const Three* values) {
        const float x = place_of(c, 0), y = place_of(c, 1);
        const int left = snapped(x - size / 2), right = snapped(x + size / 2), top = snapped(y - size / 2), bottom = snapped(y + size / 2);
        if (left >= right || top >= bottom)
            return;
        fill(face, {{c, c, c}, {left, right, left}, {top, top, bottom}}, values);
        fill(face, {{c, c, c}, {right, right, left}, {top, bottom, bottom}}, values);
        const std::uint32_t mode = face.front & kLines;
        for (std::size_t k = picture.triangles.size() - 2; k < picture.triangles.size() && draw.sprites; k++) {
            // From 0 at the left to 1 at the right side, and from 0 at the upper one to 1 or back.
            // At a triangle's corner it is 0, or no number if that has no area.
            const Triangle& t = picture.triangles[k];
            float* const place = picture.values.data() + t.values + t.held - 6;
            for (unsigned n = 0; n < 3; n++) {
                place[n] = (mode == kPlaceUp || mode == kPlaceDown) && t.x[n] == right ? 1.0f : 0.0f;
                place[n + 3] = (mode == kPlaceUp && t.y[n] == top) || (mode == kPlaceDown && t.y[n] == bottom) ? 1.0f : 0.0f;
            }
        }
    };

    if (draw.ends < 3) {  // lines and points are always seen from the front
        if (draw.ends == 2)
            cut({0, 1});
        else
            cut({0});
        if (corners.size() != draw.ends)
            return;
        if (draw.ends == 2)
            return line(front, corner_at(&places[corners[0]]), corner_at(&places[corners[1]]), nullptr);
        const float size = places[corners[0] + draw.size_at];
        if (std::isnan(size))
            throw GpuUnknown("a point whose width is not a number");
        return point(front, corner_at(&places[corners[0]]), std::clamp(size, 1.0f, kMostPoint), nullptr);
    }
    cut({0, 1, 2});
    for (std::size_t fan = 1; fan + 1 < corners.size(); fan++) {
        const Corner a = corner_at(&places[corners[0]]), b = corner_at(&places[corners[fan]]), c = corner_at(&places[corners[fan + 1]]);
        const std::array<int, 3> x{on_screen(a, 0), on_screen(b, 0), on_screen(c, 0)}, y{on_screen(a, 1), on_screen(b, 1), on_screen(c, 1)};
        const std::int64_t area = std::int64_t{x[1] - x[0]} * (y[2] - y[0]) - std::int64_t{x[2] - x[0]} * (y[1] - y[0]);
        // Front faces are the ones that run with the clock on the screen. Whatever way they are drawn
        // one side is culled, but none where the vertices are on the screen already.
        const std::uint32_t culled = placed ? 0 : state.cull & 3;
        if ((culled == 1 && area > 0) || (culled == 2 && area < 0))
            continue;
        const Face& face = (state.front & kTwoSided) && area < 0 ? back : front;
        if (const std::uint32_t mode = face.front & kLines) {
            // Its sides or its corners, in the way they go round, with the values that the triangle
            // has there. One without an area has them too if its corners are three; its values are none.
            const auto same = [&](unsigned m, unsigned n) { return x[m] == x[n] && y[m] == y[n]; };
            if (same(0, 1) || same(1, 2) || same(2, 0))
                continue;
            std::vector<float>& held = hand.values_from;
            held.assign(a.at, a.at + stride);
            held.insert(held.end(), b.at, b.at + stride);
            held.insert(held.end(), c.at, c.at + stride);
            const Three values{{Corner{&held[0], a.over}, Corner{&held[stride], b.over}, Corner{&held[std::size_t{2} * stride], c.over}}, x, y};
            for (unsigned n = 0; n < 3; n++) {
                if (mode == kSidesAsLines)
                    cut({n, (n + 1) % 3});
                else
                    cut({n});
                if (mode == kSidesAsLines && corners.size() == 2)
                    line(face, corner_at(&places[corners[0]]), corner_at(&places[corners[1]]), &values);
                else if (mode == kCornersAsPoints && corners.size() == 1)
                    point(face, corner_at(&places[corners[0]]), static_cast<float>((face.front >> kWidthAt) + 1), &values);
            }
            return;
        }
        if (area > 0)
            fill(face, {{a, b, c}, x, y}, nullptr);
        else if (area < 0)
            fill(face, {{a, c, b}, {x[0], x[2], x[1]}, {y[0], y[2], y[1]}}, nullptr);
    }
}

std::uint64_t Renderer::scene(Addr directory, const Command& command, const CodeBases& bases) {
    return scene(directory, command[kTarget], {command[kBackground], command[kBackground + 1], command[kBackground + 2]},
                 GpuView(bus_, directory).words<64>(command[kDetails]), bases);
}

std::uint64_t Renderer::scene(Addr directory, std::uint32_t of, const std::array<std::uint32_t, 3>& background, const Details& details, const CodeBases& bases) {
    const auto found = targets_.find({directory, of});
    if (found == targets_.end())
        throw GpuUnknown("a picture without any geometry");
    Target& target = found->second;
    GpuView memory(bus_, directory);
    textures_.next_scene();
    programs_.next_scene();
    for (unsigned n = 0; n < 2; n++) {
        const unsigned at = kConversions + 4 * n;
        textures_.conversions[n] = {details[at], details[at + 1], details[at + 2], details[at + 3], details[kConversions + 8 + n], details[kConversions + 10 + n]};
    }
    for (const auto& word : kAlways)
        if ((details[word.at] & ~word.loose) != word.value)
            throw GpuUnknown("details with " + hex(details[word.at]) + " in word " + std::to_string(word.at));
    // The tiler's samples are the picture's.
    if (details[36] != target.places || details[8] != (target.samples ? 2u : 0u))
        throw GpuUnknown("details with samples " + hex(details[36]) + " and " + hex(details[8]));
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
    if (picture.samples == 1 && target.places != kMiddle)
        throw GpuUnknown("a sample at " + hex(target.places));
    for (unsigned n = 0; n < picture.samples; n++) {
        picture.sample_x[n] = static_cast<int>(target.places >> (8 * n) & 15);
        picture.sample_y[n] = static_cast<int>(target.places >> (8 * n + 4) & 15);
    }

    // The program at the end of a tile gives six words to what writes it to memory.
    {
        if (!details[kTileData])
            throw GpuUnknown("a picture without a program for the end of a tile");
        std::uint32_t at = usse_address(bases, memory.word(details[kTileProgram]));
        std::array<std::uint32_t, 6> surface{};
        if (memory.words<2>(at) != std::array<std::uint32_t, 2>{0, 0xFA44'0700})
            throw GpuUnknown("a program for the end of a tile");
        for (std::uint32_t n = 0; n < 6; n++) {
            const auto [low, high] = memory.words<2>(at += 8);
            if ((high & 0xFFFC'0E0F) != 0xFCA0'0000 || low >> 21 != n)
                throw GpuUnknown("an instruction for the end of a tile: " + hex(high) + " " + hex(low));
            surface[n] = (low & 0x1F'FFFF) | (high >> 4 & 31) << 21 | (high >> 12 & 63) << 26;
        }
        // The last one says how: the mean of the samples or all of them, dithered, with gamma.
        const auto [low, high] = memory.words<2>(at + 8);
        const std::uint32_t gamma = high >> 22 & 3;
        const bool mean = low & 0x0040'0000, dither = low & 0x0200'0000;
        if ((low & ~0x0240'0000u) != 0x0120'0082 || (high & ~0x00C0'0000u) != 0xFB24'0000 || gamma == 2 || (mean && picture.samples == 1))
            throw GpuUnknown("how the program for the end of a tile ends: " + hex(high) + " " + hex(low));
        picture.every = picture.samples > 1 && !mean;
        const unsigned fine_x = picture.every ? picture.fine_x() : 1, fine_y = picture.every ? picture.fine_y() : 1;
        picture.colour.set_up(memory, surface, gamma == 0 ? ColourPacking::Gamma::None : gamma == 1 ? ColourPacking::Gamma::First : ColourPacking::Gamma::Both, dither,
                              picture.width * fine_x, picture.height * fine_y);
        picture.words = picture.colour.registers();
        if (mean && picture.colour.written() && picture.colour.channels() == Channels::Floats)
            throw GpuUnknown("the mean of samples of a picture of format " + hex(surface[0]));
    }

    if ((details[kDepthControl] & kDepthKept) && details[kDepthBase])
        throw GpuUnknown("a depth surface from " + hex(details[kDepthBase]));
    picture.surface.set_up(memory, details[kDepthControl], {details[kDepthAt], details[kDepthAt + 1], details[kDepthAt + 2], details[kDepthAt + 3]},
                           picture.width * picture.fine_x(), picture.height * picture.fine_y());
    picture.masked = !picture.mask || picture.surface.keeps_mask();

    picture.background = shading(memory, bases, background, nullptr, job->later, &picture);
    // What the triangles need of the memory. The triangles themselves are set up by whoever
    // draws the picture, so it is not known yet which of a draw's sides are seen.
    job->draws = std::move(target.draws);
    job->shaded.resize(job->draws.size());
    picture.shadings.reserve(job->draws.size());
    PictureTime time;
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
                job->counts = std::vector<std::atomic<std::uint32_t>>(kCounters);
                job->counters.resize(kCounters);
                picture.counts = job->counts.data();
            }
            job->counters[counter_of(front, bias)].used = true;
        };
        side(state.front, state.bias);
        if (state.front & kTwoSided)
            side(state.back[0], state.back[1]);
        if (!shades)
            continue;
        try {
            job->shaded[n].shading = &picture.shadings.emplace_back(shading(memory, bases, state.shader, &state, job->later));
            time.draw(job->shaded[n].shading->time(draw, (state.front >> 25 & 7) == 0));
            picture.reads_memory |= job->shaded[n].shading->reads_memory;
            job->draws[n].sprites = job->shaded[n].shading->sprites;
            const auto points = [&](std::uint32_t mode) { return draw.ends == 1 || (draw.ends == 3 && (mode & kLines) == kCornersAsPoints); };
            if (draw.sprites && !(points(state.front) && (!(state.front & kTwoSided) || points(state.back[0]))))
                throw GpuUnknown("a place in a point for what is none");
        } catch (...) {
            job->shaded[n].failure = std::current_exception();
        }
    }
    // Visibility goes to the first core's table.
    for (std::uint32_t n = 0; n < job->counters.size(); n++)
        if (Job::Counter& counter = job->counters[n]; counter.used) {
            counter.address = details[kVisibilityAt] + 4 * n;
            try {
                counter.at = memory.page(counter.address) + counter.address % GpuView::kPage;
            } catch (const GpuFault&) {  // which only matters if there is something to write
            }
        }
    targets_.erase(found);
    const std::uint64_t clocks = time.clocks({picture.width, picture.height, picture.samples, picture.words > 1, picture.surface.loads(), picture.surface.stores()});
    hand_over(std::move(job));
    return clocks;
}

void Renderer::prepare(Job& job, Hand& hand) {
    Picture& picture = job.picture;
    const unsigned across = (picture.width + kTile - 1) / kTile, down = (picture.height + kTile - 1) / kTile;
    for (std::size_t d = 0; d < job.draws.size(); d++) {
        const Draw& draw = job.draws[d];
        const State& state = draw.state;
        const std::uint32_t clip = state.clip[0] >> 30;
        if (clip == 3)
            throw GpuUnknown("a primitive that is clipped by " + hex(state.clip[0]));
        if (clip == 1)
            continue;  // to nothing
        for (unsigned n = 0; n < draw.corners.size() / draw.ends; n++) {
            const std::size_t first = picture.triangles.size();
            set_up(draw, n, picture, hand);
            for (std::size_t k = first; k < picture.triangles.size(); k++) {
                Triangle& t = picture.triangles[k];
                const std::uint32_t pass = t.front >> 25 & 7;
                if (pass > kMaskUpdate && pass != kDepthReplace)
                    throw GpuUnknown("a primitive with " + hex(t.front));
                if (pass == kMaskUpdate) {
                    picture.masked = true;
                    t.shading = &job.none;
                } else if (t.front & kNoShader) {
                    t.shading = &job.none;
                } else {
                    if (job.shaded[d].failure)
                        std::rethrow_exception(job.shaded[d].failure);
                    t.shading = job.shaded[d].shading;
                }
                if (t.front & kVisibility)
                    job.counters[counter_of(t.front, t.index)].set = (t.front & kSetVisible) != 0;
                t.right = std::min(t.right, static_cast<int>(picture.width) - 1);
                t.bottom = std::min(t.bottom, static_cast<int>(picture.height) - 1);
                if (clip == 2) {
                    t.left = std::max(t.left, static_cast<int>((state.clip[0] >> 16 & 0xFF) * kTile));
                    t.top = std::max(t.top, static_cast<int>((state.clip[1] >> 16 & 0xFF) * kTile));
                    t.right = std::min(t.right, static_cast<int>(((state.clip[0] & 0xFF) + 1) * kTile) - 1);
                    t.bottom = std::min(t.bottom, static_cast<int>(((state.clip[1] & 0xFF) + 1) * kTile) - 1);
                }
            }
        }
    }
    // Counted, then put in place
    const auto tiles_of = [&](const Triangle& t, auto&& work) {
        for (int y = t.top / 32; y <= t.bottom / 32 && t.top <= t.bottom; y++)
            for (int x = t.left / 32; x <= t.right / 32 && t.left <= t.right; x++)
                work(static_cast<std::size_t>(y) * across + static_cast<std::size_t>(x));
    };
    picture.starts.assign(std::size_t{across} * down + 1, 0);
    for (const Triangle& t : picture.triangles)
        tiles_of(t, [&](std::size_t tile) { picture.starts[tile + 1]++; });
    std::partial_sum(picture.starts.begin(), picture.starts.end(), picture.starts.begin());
    picture.binned.resize(picture.starts.back());
    std::vector<std::uint32_t> next = picture.starts;
    for (std::size_t k = 0; k < picture.triangles.size(); k++)
        tiles_of(picture.triangles[k], [&](std::size_t tile) { picture.binned[next[tile]++] = static_cast<std::uint32_t>(k); });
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
    p.repeats = p.colour.written() && !p.every && !p.surface.loads() && !p.surface.stores() && !p.reads_memory && !p.background.reads_memory;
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
            add(i.value, i.channels, i.given, i.format, i.value_inside, i.place, i.place_inside, i.divisor, i.cube, i.as, i.share.count, std::bit_cast<std::uint32_t>(i.share.of), i.registers);
            add_number(i.texture ? i.texture->number : 0);
        }
        s.look = look();
    }
}

void Renderer::draw_picture(Job& job, Hand& hand) {
    job.later.load();
    // The lists have the room that the pictures before needed.
    const auto swap_lists = [&] {
        job.picture.triangles.swap(hand.triangles);
        job.picture.values.swap(hand.values);
        job.picture.binned.swap(hand.binned);
        job.picture.starts.swap(hand.starts);
    };
    swap_lists();
    job.picture.triangles.clear();
    job.picture.values.clear();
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
    const Picture& picture = job.picture;
    const unsigned across = (picture.width + kTile - 1) / kTile;
    const auto kept_at = [&](unsigned x, unsigned y) { return std::size_t{y} * kTilesAcross + x; };
    if (const std::size_t all = kept_at(0, (picture.height + kTile - 1) / kTile); picture.repeats && kept_tiles_.size() < all)
        kept_tiles_.resize(all);
    hand.workers.run(picture.starts.size() - 1, [&](unsigned worker, std::size_t n) {
        const auto x = static_cast<unsigned>(n % across), y = static_cast<unsigned>(n / across);
        draw_tile(picture, x, y, *hand.tiles[worker], picture.repeats ? &kept_tiles_[kept_at(x, y)] : nullptr);
    });
    for (std::size_t n = 0; n < job.counts.size(); n++)
        if (const std::uint32_t seen = job.counts[n].load()) {
            const Job::Counter& counter = job.counters[n];
            if (!counter.at)
                throw GpuFault("it needs " + hex(counter.address) + " for what is visible, which is no memory");
            std::uint32_t value = 1;
            if (!counter.set) {
                std::memcpy(&value, counter.at, 4);
                value += seen;
            }
            std::memcpy(counter.at, &value, 4);
        }
    swap_lists();
}

void Renderer::hand_over(std::unique_ptr<Job> job) {
    Picture& picture = job->picture;
    // Every place that the picture is drawn to, or read from while it is drawn
    const auto for_places = [&](auto&& work) {
        picture.colour.for_pages(work);
        picture.surface.for_pages(work);
        for (Job::Counter& counter : job->counters)
            if (counter.at)
                work(counter.at);
    };
    bool gated = apart_ && !picture.reads_memory && !picture.background.reads_memory;
    if (gated)
        for_places([&](std::uint8_t*& at) { gated = gated && ram_gate::inside(at); });
    if (!gated) {
        finish();
        return draw_picture(*job, *hands_[0]);
    }
    for_places([&](std::uint8_t*& at) {
        job->places.push_back(reinterpret_cast<std::uint8_t*>(reinterpret_cast<std::uintptr_t>(at) & ~std::uintptr_t{ram_gate::kPage - 1}));
        at = ram_gate::inside(at);
    });
    const auto in_order = [](std::vector<std::uint8_t*>& pages) {
        std::sort(pages.begin(), pages.end());
        pages.erase(std::unique(pages.begin(), pages.end()), pages.end());
    };
    in_order(job->places);
    job->closed = job->places;
    job->closed.insert(job->closed.end(), job->later.pages.begin(), job->later.pages.end());
    in_order(job->closed);
    job->textures = textures_.used();
    job->loads = job->later.loads();
    constexpr unsigned kSmall = 4;  // tiles
    job->quick = ((picture.width + kTile - 1) / kTile) * ((picture.height + kTile - 1) / kTile) <= kSmall;
    constexpr std::uint64_t kWaiting = 16;  // pictures, each with its triangles
    if (handed_ >= kWaiting)
        wait_for(handed_ + 1 - kWaiting);
    ram_gate::close(job->closed);
    job->number = ++handed_;
    std::vector<std::shared_ptr<const Texture>> released;
    {
        const std::lock_guard lock(mutex_);
        for (const std::unique_ptr<Job>& other : jobs_)
            if (!other->done && job->follows(*other))
                job->after.push_back(other->number);
        jobs_.push_back(std::move(job));
        released.swap(released_);
    }
    more_.notify_all();
}

void Renderer::draw_jobs(bool quick) {
    std::unique_lock lock(mutex_);
    while (true) {
        const auto next = std::find_if(jobs_.begin(), jobs_.end(), [&](const auto& one) { return one->quick == quick && !one->begun && one->after.empty(); });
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
        ram_gate::open(job->closed);
        lock.lock();
        job->done = true;
        if (failure && (!failure_ || job->number < failed_)) {
            failure_ = failure;
            failed_ = job->number;
        }
        for (const std::unique_ptr<Job>& other : jobs_)
            std::erase(other->after, job->number);
        std::vector<std::unique_ptr<Job>> past;
        while (!jobs_.empty() && jobs_.front()->done) {
            past.push_back(std::move(jobs_.front()));
            jobs_.pop_front();
            std::vector<std::shared_ptr<const Texture>>& textures = past.back()->textures;
            std::move(textures.begin(), textures.end(), std::back_inserter(released_));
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

void Renderer::apart(bool on) {
    finish();
    apart_ = on;
    for (const bool quick : {false, true})
        if (on && !artists_[quick].joinable())
            artists_[quick] = std::thread([this, quick] { draw_jobs(quick); });
}

bool Renderer::Tile::same_in_all(unsigned line) const {
    for (unsigned row = 0; row < 2; row++) {
        std::uint32_t any = 0;
        for (unsigned k = 0; k < samples; k++)
            any |= covered[k][line + row];
        for (unsigned o = 0; o < words; o++) {
            const std::size_t at = std::size_t{(o * kTile + line + row) * kTile};
            for (unsigned k = 1; k < samples; k++)
                if (unlike(&sample[0].colour[at], &sample[k].colour[at]) & any)
                    return false;
        }
    }
    return true;
}

bool Renderer::Tile::describe(const Picture& picture, std::size_t tile) {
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
    for (std::uint32_t at = picture.starts[tile]; at < picture.starts[tile + 1]; at++) {
        const Triangle& t = picture.triangles[picture.binned[at]];
        if ((t.front & kVisibility) || key.size() > kMost)
            return false;
        add(t.shading->look, t.shading->look >> 32, t.front, t.stencil, t.x[0], t.y[0], t.x[1], t.y[1], t.x[2], t.y[2], t.left, t.top, t.right, t.bottom,
            std::uint32_t{t.flat} << 8 | std::uint32_t{t.kind});
        add_all(t.between);
        add_all(t.depth);
        if (!t.flat)
            add_floats(t.w, 3);
        add_floats(picture.values.data() + t.values, t.held);
    }
    // The background has given all the samples of a pixel the same.
    key.insert(key.end(), sample[0].colour.begin(), sample[0].colour.begin() + std::size_t{words} * kTile * kTile);
    return true;
}

template <typename Bits, typename Work>
void Renderer::Tile::groups(const Shading& shading, unsigned first, unsigned last, Bits&& bits, Work&& work) {
    group.count = 0;
    for (unsigned line = first; line <= last; line += 2) {
        std::uint32_t upper = bits(line), lower = bits(line + 1);
        if (!(upper | lower))
            continue;
        if (shading.reads_memory)  // it runs for all pixels, for it could fail for any
            upper = lower = ~0u;
        for (unsigned x = 0; x < kTile; x += 8) {
            const bool any = (upper | lower) >> x & 255;
            const bool above = shading.pieces ? any : upper >> x & 255, below = shading.pieces ? any : lower >> x & 255;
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

template <typename After>
void Renderer::Tile::shade(const Shading& shading, const Triangle* t, unsigned tile_x, unsigned tile_y, unsigned first, unsigned last, After&& after) {
    const auto& results = shading.program->results;
    if (shading.plain) {
        for (unsigned k = 0; k < samples; k++)
            for (unsigned o = 0; o < words; o++)
                for (unsigned line = first; line <= last && results[o].same; line++)
                    place_colour(&sample[k].colour[(o * kTile + line) * kTile], results[o].value, covered[k][line]);
        return;
    }
    if (t) {
        const double left = tile_x * kTile, top = tile_y * kTile;
        if (!t->flat)
            w = t->between.value(t->w, left, top);
        planes.resize(t->held / 3);
        for (std::size_t n = 0; n < planes.size(); n++)
            planes[n] = t->between.value(values + t->values + 3 * n, left, top);
    }
    const auto place = [&](unsigned k) {
        after(k);
        const Covered& here = covered[k];
        for (unsigned o = 0; o < words; o++) {
            if (results[o].untouched)
                continue;
            const std::uint32_t* const colours = results[o].same ? nullptr : machine.result(*shading.program, o);
            group.eights([&](unsigned lane, unsigned line, unsigned x) {
                std::uint32_t* const to = &sample[k].colour[(o * kTile + line) * kTile + x];
                const unsigned bits = here[line] >> x & 255;
                if (!colours)
                    place_colour(to - x, results[o].value, bits << x);
                else if (bits == 255)
                    std::memcpy(to, colours + lane, 8 * sizeof *to);
                else if (bits)
                    place_eight(to, colours + lane, bits);
            });
        }
    };
    // A pixel's samples only differ in what is there already: mostly they are shaded once.
    std::uint32_t once = ~0u;  // a bit for each line
    for (unsigned line = first; line <= last && samples > 1 && shading.needs_there; line += 2)
        if (!same_in_all(line))
            once &= ~(3u << line);
    groups(shading, first, last, [&](unsigned line) {
        std::uint32_t any = 0;
        for (unsigned k = 0; k < samples && (once >> line & 1); k++)
            any |= covered[k][line];
        return any;
    }, [&] {
        run(shading, t, tile_x, tile_y, sample[0]);
        for (unsigned k = 0; k < samples; k++)
            place(k);
    });
    for (unsigned k = 0; k < samples && once != ~0u; k++)
        groups(shading, first, last, [&](unsigned line) { return once >> line & 1 ? 0 : covered[k][line]; }, [&] {
            run(shading, t, tile_x, tile_y, sample[k]);
            place(k);
        });
}

void Renderer::Tile::run(const Shading& s, const Triangle* t, unsigned tile_x, unsigned tile_y, const Sample& there) {
    const unsigned lanes = group.lanes();
    struct Places {
        alignas(32) float x[kLanes], y[kLanes];
        Divisors over_w;
    };
    Places middles_of, insides;  // where in the tile the pixels are, and what 1 / w is there
    alignas(32) float place[3][kLanes], value[4][kLanes];
    const auto places = [&](unsigned left, unsigned top, float* x, float* y) {
        group.eights([&](unsigned lane, unsigned line, unsigned first) {
            middles(left + first, x + lane);
            std::fill_n(y + lane, 8, static_cast<float>(top + line) + 0.5f);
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
    alignas(32) float over[kLanes], below[kLanes];  // how far that is from the middle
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
        for (unsigned n = 0; n < lanes; n++)
            insides.x[n] = middles_of.x[n] + over[n], insides.y[n] = middles_of.y[n] + below[n];
        find_w(insides);
    }
    const auto interpolate = [&](int from, float* to, bool inside) {
        inside = inside && apart;
        const Places& at = inside ? insides : middles_of;
        if (from >= 4) {
            const bool in_point = from >= kInPoint;
            vitaemu::interpolate(planes[static_cast<std::size_t>(in_point ? from - kInPoint : from - 4) + (in_point ? planes.size() - 2 : 0)], at.x, at.y, to, lanes);
            if (!t->flat && !in_point)
                divide(to, at.over_w, lanes);
            return;
        }
        alignas(32) float x[kLanes], y[kLanes];
        places(tile_x * kTile, tile_y * kTile, x, y);
        std::copy_n(from ? y : x, lanes, to);
        for (unsigned n = 0; n < lanes && inside; n++)
            to[n] += (from ? below : over)[n];
    };
    const auto registers = [&](unsigned reg) { return reinterpret_cast<std::uint32_t(*)[kLanes]>(&machine.primary[reg]); };
    unsigned reg = 0;
    for (const Shading::Input& i : s.inputs) {
        if (i.value >= 0) {
            for (unsigned c = 0; c < i.channels; c++) {
                float* const to = i.format == UsseFormat::F32 ? reinterpret_cast<float*>(machine.primary[reg + c].data()) : value[c];
                if (c < i.given)
                    interpolate(i.value + static_cast<int>(c), to, i.value_inside);
                else
                    std::fill_n(to, lanes, c == 3 ? 1.0f : 0.0f);
            }
            if (i.format == UsseFormat::F32) {
                reg += i.channels;
            } else if (i.format == UsseFormat::F16) {
                for (unsigned c = 0; c < i.channels; c += 2)
                    as_halves(value[c], c + 1 < i.channels ? value[c + 1] : nullptr, machine.primary[reg++].data(), lanes);
            } else {
                const float* const from[4] = {value[0], i.channels > 1 ? value[1] : nullptr, i.channels > 2 ? value[2] : nullptr, i.channels > 3 ? value[3] : nullptr};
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
            const bool as_is = i.as == Texture::As::Stored && texture.raw == Texture::Raw::Byte && texture.floats.empty();
            group.eights([&](unsigned lane, unsigned line, unsigned first) {
                const unsigned y = std::min(tile_y * kTile + line, texture.height - 1), left = tile_x * kTile + first;
                if (as_is && left + 8 <= texture.width) {
                    std::memcpy(&machine.primary[reg][lane], &texture.pixels[std::size_t{y} * texture.width + left], 8 * sizeof(std::uint32_t));
                    return;
                }
                for (unsigned n = 0; n < 8; n++) {
                    const unsigned x = std::min(left + n, texture.width - 1);
                    if (as_is)
                        machine.primary[reg][lane + n] = texture.pixel(x, y);
                    else
                        texture.pixel(x, y, lane + n, texels);
                }
            });
            if (!as_is)
                texture.registers(i.as, i.share, texels, registers(reg), lanes);
        } else {
            for (int c = 0; c < (i.cube ? 3 : 2); c++)
                interpolate(i.place + c, place[c], i.place_inside);
            if (i.divisor) {
                interpolate(i.place + static_cast<int>(i.divisor), value[0], i.place_inside);
                for (unsigned c = 0; c < 2; c++)
                    for (unsigned n = 0; n < lanes; n++)
                        place[c][n] /= value[0][n];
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
    for (unsigned o = 0; o < words && s.needs_there; o++)
        group.eights([&](unsigned lane, unsigned line, unsigned first) {
            std::memcpy(&machine.output[o][lane], &there.colour[(o * kTile + line) * kTile + first], 8 * sizeof(std::uint32_t));
        });
    machine.run(*s.program, const_cast<UsseMachine::Uniforms&>(s.uniforms), s.textures, lanes, view ? &*view : nullptr);
}

namespace {
// The eight tests in their order: never, less, equal, less or equal, and what is not any of these.
template <typename T>
bool passes(std::uint32_t test, T value, T kept) {
    return (test & 1 && value < kept) || (test & 2 && value == kept) || (test & 4 && value > kept);
}

std::uint8_t changed(std::uint32_t how, std::uint8_t kept, std::uint8_t reference) {
    switch (how) {
    case 0:
        return kept;
    case 1:
        return 0;
    case 2:
        return reference;
    case 3:
        return kept == 255 ? kept : static_cast<std::uint8_t>(kept + 1);
    case 4:
        return kept == 0 ? kept : static_cast<std::uint8_t>(kept - 1);
    case 5:
        return static_cast<std::uint8_t>(~kept);
    case 6:
        return static_cast<std::uint8_t>(kept + 1);
    default:
        return static_cast<std::uint8_t>(kept - 1);
    }
}
}  // namespace

void Renderer::draw_tile(const Picture& picture, unsigned tile_x, unsigned tile_y, Tile& tile, KeptTiles* kept) const {
    tile.words = picture.words;
    tile.samples = picture.samples;
    tile.sample_x = picture.sample_x, tile.sample_y = picture.sample_y;
    tile.surface = &picture.colour;
    if (picture.background.own)
        picture.colour.fetch(tile_x, tile_y);
    const std::size_t here = std::size_t{tile_y} * ((picture.width + kTile - 1) / kTile) + tile_x;
    // What of the samples is looked at at all. The background gives every pixel its colour.
    bool depths = picture.surface.loads() || picture.surface.stores(), marks = depths;
    for (std::uint32_t at = picture.starts[here]; at < picture.starts[here + 1] && !(depths && marks); at++) {
        const Triangle& t = picture.triangles[picture.binned[at]];
        const std::uint32_t front = t.front;
        depths |= (front >> 22 & 7) != 7 || !(front & kDepthStays) || (front & (kStencilTest | kVisibility)) || t.shading->late;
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
    if (picture.reads_memory || picture.background.reads_memory)
        tile.view.emplace(bus_, picture.directory);
    // The samples of the tile's pixels, and where the surface in memory has them.
    const unsigned wide = std::min(kTile, picture.width - tile_x * kTile), high = std::min(kTile, picture.height - tile_y * kTile);
    const auto for_samples = [&](auto&& work) {
        for (unsigned k = 0; k < picture.samples; k++) {
            const unsigned fine_x = picture.fine_x(), fine_y = picture.fine_y();
            const unsigned right = fine_x > 1 && picture.sample_x[k] >= kFine / 2, lower = fine_y > 1 && picture.sample_y[k] >= kFine / 2;
            for (unsigned y = 0; y < high; y++)
                for (unsigned x = 0; x < wide; x++)
                    work(tile.sample[k], y * kTile + x, (tile_x * kTile + x) * fine_x + right, (tile_y * kTile + y) * fine_y + lower);
        }
    };
    if (picture.surface.loads())
        for_samples([&](Tile::Sample& s, std::size_t at, unsigned x, unsigned y) {
            DepthSurface::Sample value{s.depth[at], s.stencil[at], s.mask[at]};
            picture.surface.load(x, y, value);
            s.depth[at] = value.depth;
            s.stencil[at] = value.stencil;
            s.mask[at] = value.mask;
        });
    const auto nothing = [](unsigned) {};
    if (picture.background.as_it_was)  // which has pixels of one word
        for (unsigned n = 0; n < kTile * kTile; n += 8)
            for (unsigned k = 0; k < picture.samples; k++) {
                if (k)
                    std::copy_n(&tile.sample[0].colour[n], 8, &tile.sample[k].colour[n]);
                else
                    picture.colour.load_eight(tile_x * kTile + n % kTile, tile_y * kTile + n / kTile, &tile.sample[0].colour[n]);
            }
    if (!picture.background.as_it_was) {
        for (unsigned k = 0; k < picture.samples; k++)
            tile.covered[k].fill(~0u);
        tile.shade(picture.background, nullptr, tile_x, tile_y, 0, kTile - 1, nothing);
    }

    // The same background under the same triangles was drawn before: then the colours are known.
    if (kept && picture.starts[here] != picture.starts[here + 1] && tile.describe(picture, here)) {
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

    const int left = static_cast<int>(tile_x * kTile), top = static_cast<int>(tile_y * kTile);
    tile.values = picture.values.data();
    // Depth goes to memory in parts of 32 x 32 samples: of each, whether some shape is in it, if
    // only at its edge and whether or not a pixel is
    const unsigned parts = picture.fine_x() * picture.fine_y(), part_wide = kTile / picture.fine_x(), part_high = kTile / picture.fine_y();
    unsigned touched = 0;
    const auto touch = [&](const Triangle& t, const std::int64_t (&at_corner)[3], const std::int64_t (&across)[3], const std::int64_t (&down)[3]) {
        for (unsigned p = 0; p < parts; p++) {
            const int x = static_cast<int>(p % picture.fine_x() * part_wide), y = static_cast<int>(p / picture.fine_x() * part_high);
            const int wide = static_cast<int>(part_wide), high = static_cast<int>(part_high);
            bool in = t.left < left + x + wide && t.right >= left + x && t.top < top + y + high && t.bottom >= top + y;
            for (unsigned n = 0; n < 3; n++)
                in = in && at_corner[n] + across[n] * (across[n] > 0 ? x + wide : x) + down[n] * (down[n] > 0 ? y + high : y) >= 0;
            touched |= unsigned{in} << p;
        }
    };
    for (std::uint32_t at = picture.starts[here]; at < picture.starts[here + 1]; at++) {
        const std::uint32_t number = picture.binned[at];
        const Triangle& t = picture.triangles[number];
        // Each side: its value at the samples of the tile's first pixel, and per pixel across and down.
        std::int64_t start[Tile::kSamples][3], at_corner[3], across[3], down[3], furthest = 0;
        // The pixels that it may have
        const int left_most = t.left, right_most = t.right, upper_most = t.top, lower_most = t.bottom;
        const bool lies = t.kind == Triangle::Lying, stands = t.kind == Triangle::Standing;
        bool outside = false, everywhere = left_most <= left && upper_most <= top && right_most >= left + 31 && lower_most >= top + 31;
        if (lies)
            everywhere &= t.x[0] <= left * kFine && t.x[1] >= (left + 32) * kFine;
        if (stands)
            everywhere &= t.y[0] <= top * kFine && t.y[1] >= (top + 32) * kFine;
        for (unsigned n = 0; n < 3; n++) {
            const bool line = t.kind != Triangle::Filled, turned = line && n == 1, none = line && n == 2;  // a line has no third side
            const unsigned from = line ? (n ? 2 : 0) : n, to = (n + 1) % 3;
            const std::int64_t dx = none ? 0 : turned ? t.x[0] - t.x[1] : t.x[to] - t.x[n], dy = none ? 0 : turned ? t.y[0] - t.y[1] : t.y[to] - t.y[n];
            const bool owns = dy < 0 || (dy == 0 && dx >= 0);  // a pixel right on a left or an upper side
            across[n] = -dy * kFine;
            down[n] = dx * kFine;
            at_corner[n] = dx * (top * kFine - t.y[from]) - dy * (left * kFine - t.x[from]);
            bool all_outside = true;
            for (unsigned k = 0; k < picture.samples; k++) {
                start[k][n] = dx * (top * kFine + picture.sample_y[k] - t.y[from]) - dy * (left * kFine + picture.sample_x[k] - t.x[from]) - (owns ? 0 : 1);
                const std::int64_t most = start[k][n] + std::max<std::int64_t>(across[n], 0) * 31 + std::max<std::int64_t>(down[n], 0) * 31;
                const std::int64_t least = start[k][n] + std::min<std::int64_t>(across[n], 0) * 31 + std::min<std::int64_t>(down[n], 0) * 31;
                all_outside &= most < 0;
                everywhere &= least >= 0;
                furthest = std::max(std::max(furthest, most), -least);
            }
            outside |= all_outside;
        }
        if (picture.surface.stores())
            touch(t, at_corner, across, down);
        if (outside)
            continue;
        const std::uint32_t front = t.front, compare = front >> 22 & 7, pass = front >> 25 & 7;
        const bool deep = compare != 7 || !(front & kDepthStays), stencils = front & kStencilTest, visible = front & kVisibility;
        const bool tested = deep || stencils || visible || picture.masked;
        const std::uint32_t counter = (front >> 12 & 3) << 12;  // the rest of the index is below

        const TilePlane depth = t.depth.in_tile(left, top);
        const auto row_of = [&](unsigned k, unsigned line) {
            return DepthRow{depth, static_cast<float>(picture.sample_x[k]) / kFine, static_cast<float>(line) + static_cast<float>(picture.sample_y[k]) / kFine, compare, (front & kDepthStays) != 0};
        };
        const auto see = [&](std::uint32_t bits) {
            if (visible && bits)
                picture.counts[counter | t.index].fetch_add(static_cast<std::uint32_t>(std::popcount(bits)), std::memory_order_relaxed);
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
            const std::uint32_t s = t.stencil, compared = s >> 8 & 0xFF;
            const std::uint8_t reference = static_cast<std::uint8_t>(front);
            std::uint8_t& there = sample.stencil[at];
            const bool stays = !stencils || passes<std::uint32_t>(s >> 25 & 7, reference & compared, there & compared);
            const bool nearer = stays && passes(compare, z, sample.depth[at]);
            if (stencils) {
                const std::uint8_t now = changed(!stays ? s >> 22 & 7 : !nearer ? s >> 19 & 7 : s >> 16 & 7, there, reference);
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
                for (std::uint32_t rest = covered; rest; rest &= rest - 1)
                    if (const auto n = static_cast<unsigned>(std::countr_zero(rest)); one(k, line, n, -1))
                        stay |= 1u << n;
                covered = stay;
            }
            see(covered);
        };
        // The same for the pixels that the program has just run for
        const auto test_group = [&](unsigned k) {
            tile.group.eights([&](unsigned lane, unsigned line, unsigned from) {
                std::uint32_t& covered = tile.covered[k][line];
                std::uint32_t stay = 0;
                for (std::uint32_t rest = covered & ~masked_out(k, line, from, 8) & 255u << from; rest; rest &= rest - 1)
                    if (const auto n = static_cast<unsigned>(std::countr_zero(rest)); one(k, line, n, static_cast<int>(lane + n - from)))
                        stay |= 1u << n;
                covered = (covered & ~(255u << from)) | stay;
                see(stay);
            });
        };

        const auto columns_of = [&](int from, int to) -> std::uint32_t {
            const int from_x = std::max(from - left, 0), to_x = std::min(to - left, 31);
            return from_x > to_x ? 0 : (~0u >> (31 - (to_x - from_x))) << from_x;
        };
        const std::uint32_t columns = columns_of(left_most, right_most);
        const int first = std::max(upper_most - top, 0) & ~1, last = std::min(lower_most - top, 31);
        if (!everywhere && first <= last && columns)
            for (unsigned k = 0; k < picture.samples; k++) {
                Sides sides{{start[k][0], start[k][1], start[k][2]}, {across[0], across[1], across[2]}, {down[0], down[1], down[2]}, furthest < 1 << 30};
                inside_lines(sides, static_cast<unsigned>(first), static_cast<unsigned>(last), columns, tile.inside[k]);
            }
        if (first > last)
            continue;
        const auto upper = static_cast<unsigned>(first), lower = static_cast<unsigned>(last) | 1;
        std::uint32_t any = 0;
        for (unsigned k = 0; k < picture.samples; k++) {
            int left_end = left_most, right_end = right_most, upper_end = upper_most, lower_end = lower_most;
            if (lies || stands) {
                const auto [least, most] = t.ends((lies ? picture.sample_x : picture.sample_y)[k]);
                int &first_end = lies ? left_end : upper_end, &last_end = lies ? right_end : lower_end;
                first_end = std::max(first_end, least), last_end = std::min(last_end, most);
            }
            const std::uint32_t across_it = left_end == left_most && right_end == right_most ? columns : columns_of(left_end, right_end);
            for (unsigned line = upper; line <= lower; line++) {
                std::uint32_t& covered = tile.covered[k][line];
                const int on_screen = top + static_cast<int>(line);
                covered = everywhere ? ~0u : on_screen >= upper_end && on_screen <= lower_end && across_it ? tile.inside[k][line] & across_it : 0;
                // A mask update sets or clears the mask, without any test.
                if (pass == kMaskUpdate) {
                    for (unsigned n = 0; n < kTile; n++)
                        if (covered >> n & 1)
                            tile.sample[k].mask[std::size_t{line} * kTile + n] = t.stencil >> 25 & 1;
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
        if (t.shading->late)  // the program first, then the tests
            tile.shade(*t.shading, &t, tile_x, tile_y, upper, lower, test_group);
        else
            tile.shade(*t.shading, &t, tile_x, tile_y, upper, lower, nothing);
    }

    if (picture.surface.stores() && touched)
        for_samples([&](Tile::Sample& s, std::size_t at, unsigned x, unsigned y) {
            if (touched >> (at / kTile / part_high * picture.fine_x() + at % kTile / part_wide) & 1)
                picture.surface.store(x, y, {s.depth[at], s.stencil[at], s.mask[at]});
        });
    if (!picture.colour.written())
        return;
    if (picture.every) {
        // Each at its place, as if the picture had so many more pixels
        const unsigned fine_x = picture.fine_x(), fine_y = picture.fine_y();
        unsigned at_place[4]{};
        for (unsigned k = 0; k < picture.samples; k++)
            at_place[(picture.sample_y[k] >= kFine / 2 ? fine_x : 0) + (fine_x > 1 && picture.sample_x[k] >= kFine / 2)] = k;
        std::array<std::uint32_t, 2 * kTile * kTile> part;
        for (unsigned part_y = 0; part_y < fine_y; part_y++)
            for (unsigned part_x = 0; part_x < fine_x; part_x++) {
                for (unsigned n = 0; n < tile.words * kTile * kTile; n++) {
                    const unsigned x = part_x * kTile + n % kTile, y = part_y * kTile + n / kTile % kTile, second = n / (kTile * kTile) * kTile * kTile;
                    part[n] = tile.sample[at_place[y % fine_y * fine_x + x % fine_x]].colour[second + y / fine_y * kTile + x / fine_x];
                }
                picture.colour.store(part.data(), tile_x * fine_x + part_x, tile_y * fine_y + part_y);
            }
        return;
    }
    if (picture.samples > 1 && picture.colour.channels() == Channels::Bytes) {
        const unsigned third = picture.samples == 4 ? 2 : 0, fourth = picture.samples == 4 ? 3 : 1;  // of two samples, each counts twice
        for (unsigned n = 0; n < tile.words * kTile * kTile; n += kTile)
            mean_of_bytes(&tile.sample[0].colour[n], &tile.sample[1].colour[n], &tile.sample[third].colour[n], &tile.sample[fourth].colour[n]);
    } else if (picture.samples > 1) {
        for (unsigned y = 0; y < high; y++)
            for (unsigned o = 0; o < tile.words; o++)
                for (unsigned x = 0; x < wide; x++) {
                    const std::size_t at = std::size_t{o * kTile + y} * kTile + x;
                    std::uint32_t of[4];
                    for (unsigned k = 0; k < picture.samples; k++)
                        of[k] = tile.sample[k].colour[at];
                    tile.sample[0].colour[at] = mean_of_samples(picture.colour.channels(), tile.words == 1, {of, picture.samples});
                }
    }
    if (kept)
        kept_words_.fetch_add(kept->keep(tile.key, {tile.sample[0].colour.data(), std::size_t{tile.words} * kTile * kTile}), std::memory_order_relaxed);
    picture.colour.store(tile.sample[0].colour.data(), tile_x, tile_y);
}

}  // namespace vitaemu
