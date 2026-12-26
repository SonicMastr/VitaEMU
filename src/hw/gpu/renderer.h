// Draws what the GPU was asked to: the geometry of a scene is transformed as its commands
// come, and the picture is drawn tile by tile once the scene is complete.
// docs/hardware/gpu.md, STANDINS row 106.
#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <exception>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "hw/gpu/gpu_memory.h"
#include "hw/gpu/gpu_queues.h"
#include "hw/gpu/gpu_time.h"
#include "hw/gpu/kept_tiles.h"
#include "hw/gpu/pds.h"
#include "hw/gpu/programs.h"
#include "hw/gpu/texture.h"
#include "hw/gpu/usse.h"

namespace vitaemu {

class Workers;

class Renderer {
public:
    using Command = GpuQueues::Geometry;

    // workers: how many host threads draw; 0 for as many as suit this PC. The picture is the same.
    explicit Renderer(Bus& bus, unsigned workers = 0);
    ~Renderer();
    void reset();
    // Both throw GpuFault for memory that is not there and GpuUnknown for whatever is asked
    // that is not known. How many clocks it takes the GPU, by gpu_time.h.
    std::uint64_t geometry(Addr directory, const Command& command, const CodeBases& bases);
    std::uint64_t scene(Addr directory, const Command& command, const CodeBases& bases);
    // The same as the units have it. target: which geometry; details: what the registers of the pixels'
    // part are set to, in the driver's order; background: what the picture has where nothing is drawn.
    using Details = std::array<std::uint32_t, 64>;
    std::uint64_t scene(Addr directory, std::uint32_t target, const std::array<std::uint32_t, 3>& background, const Details& details, const CodeBases& bases);

    // Apart: scene() only prepares a picture, and another thread draws it: one the small ones (quick),
    // which geometry is made from, one all others. A picture waits for those before it that it
    // has memory or a texture in common with. Until it is drawn, the memory that it is drawn to
    // is closed (core/ram_gate.h), so that nobody can tell.
    // A picture whose programs read memory, or that goes to memory without gates, is drawn
    // at once.
    void apart(bool on);
    // The start of a new frame: waits for the pictures from before the last one, and throws
    // what was thrown for the first of them that failed. The same for all pictures.
    void frame();
    void finish();

    static constexpr unsigned kTile = 32;
    // How many tiles were not drawn, because the same had been drawn there before
    std::uint64_t tiles_copied() const { return tiles_copied_; }
    // The memory for that. When a picture has passed the limit, all is forgotten before the next one.
    std::size_t kept_bytes() const { return kept_words_ * 4; }
    void keep_at_most(std::size_t bytes) { keep_at_most_ = bytes; }

private:
    // The registers of the tiler, which the commands of a scene change as they go.
    struct State {
        std::uint32_t front = 0, bias = 0, stencil = 0;
        std::array<std::uint32_t, 3> back{};  // the same three for back faces, when the sides differ
        std::array<std::uint32_t, 3> shader{};  // the programs that fetch for the pixels
        std::array<std::uint32_t, 2> clip{};
        std::array<float, 6> viewport{};
        std::uint32_t outputs = 0, cull = 0, coordinates = 0, halves = 0;
        float least_w = 0;
    };
    struct Draw {
        State state;
        std::vector<float> vertices;  // stride floats each: x, y, z, w, then what is interpolated
        unsigned stride = 0;
        unsigned size_at = 0;                // of a point's size among them, if they have one
        unsigned ends = 3;                   // of a triangle; 2 of a line, 1 of a point
        bool sprites = false;                // its pixels ask for their place in a point
        std::vector<std::uint32_t> corners;  // so many vertices for each
        // Of the picture, about: how many of its shapes are in it, their pixels and the tiles that they touch
        std::uint32_t seen = 0;
        double pixels = 0, tiles = 0;
    };
    struct Target {
        State state;
        UsseMachine::Uniforms uniforms{};  // of the vertices
        std::vector<Draw> draws;
        std::uint32_t screen = 0, samples = 0, places = 0;
    };
    struct Shading;
    struct Triangle;
    struct Picture;
    struct Tile;
    struct Job;
    struct Hand;  // what a thread that draws pictures has for itself

    void state_block(GpuView& memory, State& state, std::uint32_t at, unsigned words);
    void draw(GpuView& memory, const CodeBases& bases, Target& target, const std::array<std::uint32_t, 6>& words, GeometryTime::Draw& work);
    void measure(Draw& draw, unsigned width, unsigned height);
    void run_once(GpuView& memory, const CodeBases& bases, std::uint32_t shader, UsseMachine::Uniforms& uniforms);
    std::vector<const Texture*> textures_of(GpuView& memory, const UsseProgram& program, const UsseMachine::Uniforms& uniforms, TextureCache::Later* later);
    // own: the picture that is given this as its background
    Shading shading(GpuView& memory, const CodeBases& bases, const std::array<std::uint32_t, 3>& state, const State* of, TextureCache::Later& later,
                    const Picture* own = nullptr);
    // depth_step: the unit of a depth bias
    void set_up(const Draw& draw, unsigned number, Picture& picture, Hand& hand);
    void prepare(Job& job, Hand& hand);  // its triangles, from the vertices
    void draw_picture(Job& job, Hand& hand);
    void hand_over(std::unique_ptr<Job> job);
    void wait_for(std::uint64_t picture);
    void draw_jobs(bool quick);  // what the other threads do
    void number_looks(Job& job);
    void draw_tile(const Picture& picture, unsigned x, unsigned y, Tile& tile, KeptTiles* kept) const;

    Bus& bus_;
    std::map<std::array<std::uint32_t, 2>, Target> targets_;  // by the address space and what names it there
    TextureCache textures_;
    ProgramCache programs_;
    // For vertices, on threads of their own: others may be drawing meanwhile. The first is
    // also for what is the same for all of a draw.
    struct Corners;
    std::unique_ptr<Workers> corner_workers_;
    std::vector<std::unique_ptr<Corners>> corner_machines_;  // one for each worker
    std::vector<std::uint32_t> known_;           // of draw
    std::vector<std::array<float, 2>> places_;   // of measure
    // Of draw_picture: what was drawn before at each tile of the largest picture there can be, and
    // the numbers of what the tiles of a picture share
    static constexpr unsigned kTilesAcross = 4096 / kTile;
    std::vector<KeptTiles> kept_tiles_;
    mutable std::atomic<std::size_t> kept_words_{0};
    std::atomic<std::size_t> keep_at_most_{128u << 20};
    ByWords<std::uint64_t> looks_;
    std::uint64_t looks_given_ = 0;
    mutable std::atomic<std::uint64_t> tiles_copied_{0};

    // The pictures that are drawn apart, numbered from 1 on.
    bool apart_ = false;
    std::uint64_t handed_ = 0, last_frame_ = 0;
    std::mutex mutex_;  // of all that follows
    std::condition_variable more_, drawn_;
    std::deque<std::unique_ptr<Job>> jobs_;  // in their order, from the first one that is not drawn
    std::vector<std::shared_ptr<const Texture>> released_;  // for this thread to give back
    std::uint64_t finished_ = 0, failed_ = 0;  // up to which all are drawn, and the first that failed
    std::exception_ptr failure_;
    bool stop_ = false;
    std::array<std::unique_ptr<Hand>, 2> hands_;  // the second one for small pictures
    std::array<std::thread, 2> artists_;
};

}  // namespace vitaemu
