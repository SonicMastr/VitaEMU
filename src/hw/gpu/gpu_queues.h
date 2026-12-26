// The work that the driver leaves in its contexts' rings, in the order in which the
// microkernel would start it, and what is written once it is done.
// docs/hardware/gpu.md, STANDINS row 103.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <vector>

#include "core/bus.h"
#include "hw/gpu/gpu_memory.h"
#include "hw/gpu/gpu_parts.h"

namespace vitaemu {

class GpuQueues {
public:
    // A command of a render context: some of a scene's geometry, and what its picture needs.
    static constexpr unsigned kGeometryWords = 191;
    using Geometry = std::array<std::uint32_t, kGeometryWords>;

    explicit GpuQueues(Bus& bus) : bus_(bus) {}

    void reset();
    void geometry(const GpuMemory& microkernel, std::uint32_t context);  // one more command in its ring
    void transfer(const GpuMemory& microkernel, std::uint32_t context);
    void run();  // whatever has nothing left to wait for
    bool busy() const { return busy_[0] || busy_[1] || busy_[2]; }
    void hold(bool on) { held_ = on; }  // run() begins nothing

    // What does the work, and says how many clocks it takes; memory is what the context sees.
    std::function<std::uint64_t(GpuMemory& memory, const Geometry& command)> on_geometry;
    std::function<std::uint64_t(GpuMemory& memory, const Geometry& command)> on_scene;
    std::function<std::uint64_t(GpuMemory& memory, const std::vector<std::uint32_t>& words)> on_transfer;
    // The work is done, and whoever asked for it is to be told so once the clocks are over, by a
    // call of end. Until then the part begins nothing else. If this is empty that is at once.
    std::function<void(GpuPart part, std::uint64_t clocks, std::function<void()> end)> on_start;
    std::function<void()> on_done;

private:
    struct Context {
        std::uint32_t at;
        Addr directory;
        bool transfers;
        unsigned commands;
    };
    struct Scene {
        std::uint32_t context;
        Addr directory;
        Geometry command;
    };
    bool run_geometry(const Context& context);
    bool run_transfer(const Context& context);
    bool run_scene(const Scene& scene);
    void geometry_done(const Scene& of, std::uint32_t at);
    void scene_done(const Scene& scene, const std::array<std::uint32_t, 6>& target_syncs);
    void start(GpuPart part, std::uint64_t clocks, std::function<void()> end);
    bool busy(GpuPart part) const { return busy_[static_cast<unsigned>(part)]; }
    void add(const GpuMemory& microkernel, std::uint32_t context, bool transfers);

    Bus& bus_;
    std::vector<Context> contexts_;
    std::vector<Scene> scenes_;
    std::array<bool, 3> busy_{};  // by GpuPart
    bool held_ = false;
};

}  // namespace vitaemu
