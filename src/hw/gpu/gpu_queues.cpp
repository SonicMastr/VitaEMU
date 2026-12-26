#include "hw/gpu/gpu_queues.h"

#include <algorithm>
#include <string>

#include "hw/gpu/texture.h"  // GpuUnknown

namespace vitaemu {

namespace {
// A context, in words: the driver's flags, its page directory, its ring and what counts it.
constexpr unsigned kDirectory = 2, kRing = 3, kRingControl = 4;
constexpr std::uint32_t kSuspended = 0x10;

// A geometry command, in words.
constexpr unsigned kFlags = 1, kControl = 8, kDetails = 16, kSyncList = 17, kTargets = 18, kTarget = 19, kPatches = 21;
constexpr unsigned kReady = 22, kGeometryStatuses = 23, kSceneStatuses = 24;
constexpr unsigned kTransferSyncs = 25;  // the transfer queue's: writes and reads, for the geometry, then for the scene
constexpr unsigned kSources = 33, kSource = 34, kOrder = 66, kGeometryStatus = 70, kSceneStatus = 134, kPatch = 167;
constexpr std::uint32_t kFirst = 1, kLast = 2, kResumed = 4;          // of its flags
constexpr std::uint32_t kKeepsLocks = 0xC, kSignals = 0x200, kWaits = 0x400;  // of kControl, kControl and the flags
// The bits of the two that the driver can set for a kick of the library's.
constexpr std::uint32_t kFlagsKnown = 0x17C0'0477, kControlKnown = 0xEFBC;
constexpr unsigned kMostSources = 8, kMostStatuses = 32, kMostSceneStatuses = 4, kMostPatches = (GpuQueues::kGeometryWords - kPatch) / 2;
constexpr unsigned kMostWords = 26, kMostTransferSources = 3, kMostTransferStatuses = 1;

void check(bool known, const char* what, std::uint32_t value) {
    if (!known)
        throw GpuUnknown(std::string(what) + " " + std::to_string(value));
}
// A render target, in words.
constexpr unsigned kTargetBusy = 1, kStatusAt = 31, kStatus = 32;
constexpr std::uint32_t kComplete = 0x10, kGeometryDone = 0x20, kSkip = 0x40;

// A transfer command, in words.
constexpr unsigned kWords = 3, kStream = 4, kTransferSources = 30, kTransferSource = 31, kDestination = 43, kForGeometry = 47, kForScene = 51,
                   kTransferStatuses = 55, kTransferStatus = 56;

// A count of finished reads or writes: how many there must have been, and where it is.
bool reached(const GpuMemory& memory, std::uint32_t value, std::uint32_t at) { return !at || memory.word(at) == value; }
void count(GpuMemory& memory, std::uint32_t value, std::uint32_t at) {
    if (at)
        memory.set_word(at, value + 1);
}

template <typename Command>
bool all_reached(const GpuMemory& memory, const Command& command, unsigned at, unsigned pairs) {
    for (unsigned n = 0; n < pairs; n++)
        if (!reached(memory, command[at + 2 * n], command[at + 2 * n + 1]))
            return false;
    return true;
}
template <typename Command>
void set_statuses(GpuMemory& memory, const Command& command, unsigned at, unsigned statuses) {
    for (unsigned n = 0; n < statuses; n++)
        memory.set_word(command[at + 2 * n], command[at + 2 * n + 1]);
}

void take(GpuMemory& memory, std::uint32_t context, std::uint32_t size) {
    const std::uint32_t control = memory.word(context + 4 * kRingControl);
    memory.set_word(control + 4, (memory.word(control + 4) + size) & 0xFFFF);
}
std::uint32_t next(const GpuMemory& memory, std::uint32_t context) {
    return memory.word(context + 4 * kRing) + memory.word(memory.word(context + 4 * kRingControl) + 4);
}
}  // namespace

void GpuQueues::reset() {
    contexts_.clear();
    scenes_.clear();
    busy_ = {};
    held_ = false;
}

void GpuQueues::add(const GpuMemory& microkernel, std::uint32_t context, bool transfers) {
    auto found = std::find_if(contexts_.begin(), contexts_.end(), [&](const Context& c) { return c.at == context && c.transfers == transfers; });
    if (found == contexts_.end())
        found = contexts_.insert(contexts_.end(), {context, microkernel.word(context + 4 * kDirectory), transfers, 0});
    found->commands++;
}
void GpuQueues::geometry(const GpuMemory& microkernel, std::uint32_t context) { add(microkernel, context, false); }
void GpuQueues::transfer(const GpuMemory& microkernel, std::uint32_t context) { add(microkernel, context, true); }

void GpuQueues::run() {
    for (bool again = true; again && !held_;) {
        again = false;
        for (std::size_t n = 0; n < scenes_.size() && !again; n++)
            if (run_scene(scenes_[n])) {
                scenes_.erase(scenes_.begin() + static_cast<std::ptrdiff_t>(n));
                again = true;
            }
        for (auto context = contexts_.begin(); context != contexts_.end() && !again; ++context)
            if (context->transfers ? run_transfer(*context) : run_geometry(*context)) {
                // The others come before its next one.
                if (--context->commands)
                    std::rotate(context, context + 1, contexts_.end());
                else
                    contexts_.erase(context);
                again = true;
                break;
            }
    }
}

void GpuQueues::start(GpuPart part, std::uint64_t clocks, std::function<void()> end) {
    bool& busy = busy_[static_cast<unsigned>(part)];
    if (!on_start)
        return end();
    busy = true;
    on_start(part, clocks, [&busy, end = std::move(end)] {
        busy = false;
        end();
    });
}

bool GpuQueues::run_geometry(const Context& context) {
    GpuMemory memory(bus_, context.directory);
    if (busy(GpuPart::Geometry) || (memory.word(context.at) & kSuspended))
        return false;
    const std::uint32_t at = next(memory, context.at);
    Geometry c{};
    memory.read(at, c.data(), sizeof c);
    const std::uint32_t target = c[kTarget];
    if (!(c[kReady] & 1) || !all_reached(memory, c, kTransferSyncs, 2) || ((c[kFlags] & kWaits) && !reached(memory, c[kOrder + 2], c[kOrder + 3])))
        return false;
    check(!(c[kFlags] & ~kFlagsKnown), "a geometry command with flags", c[kFlags]);
    check(!(c[kControl] & ~kControlKnown), "a geometry command with control", c[kControl]);
    check(c[kSources] <= kMostSources, "a geometry command with sources:", c[kSources]);
    check(c[kGeometryStatuses] <= kMostStatuses, "a geometry command with statuses:", c[kGeometryStatuses]);
    check(c[kSceneStatuses] <= kMostSceneStatuses, "a geometry command with scene statuses:", c[kSceneStatuses]);
    check(c[kPatches] <= kMostPatches, "a geometry command with patches:", c[kPatches]);
    std::uint32_t status = memory.word(target + 4 * kStatus);
    if (c[kFlags] & (kFirst | kResumed)) {
        if (!(status & kComplete))
            return false;  // the last scene of this target has no picture yet
        status &= ~(kComplete | kGeometryDone | kSkip);
    }
    const std::uint64_t clocks = on_geometry ? on_geometry(memory, c) : 0;
    memory.set_word(target + 4 * kStatus, status);
    start(GpuPart::Geometry, clocks, [this, of = Scene{context.at, context.directory, c}, at] { geometry_done(of, at); });
    return true;
}

void GpuQueues::geometry_done(const Scene& of, std::uint32_t at) {
    GpuMemory memory(bus_, of.directory);
    const Geometry& c = of.command;
    memory.set_word(at + 4 * kReady, c[kReady] & ~1u);
    for (unsigned n = 0; n < c[kPatches]; n++)
        memory.set_word(memory.word(at + 4 * (kPatch + 2 * n)), memory.word(at + 4 * (kPatch + 2 * n + 1)));
    count(memory, c[kTransferSyncs + 2], c[kTransferSyncs + 3]);
    set_statuses(memory, c, kGeometryStatus, c[kGeometryStatuses]);
    if (c[kFlags] & kLast) {
        const std::uint32_t status = c[kTarget] + 4 * kStatus;
        memory.set_word(status, memory.word(status) | kGeometryDone);
        scenes_.push_back(of);
    } else {
        memory.set_word(c[kTargets] + 4 * kTargetBusy, memory.word(c[kTargets] + 4 * kTargetBusy) + 1);
    }
    take(memory, of.context, c[0]);
    if (on_done)
        on_done();
}

bool GpuQueues::run_scene(const Scene& scene) {
    if (busy(GpuPart::Pixels))
        return false;
    GpuMemory memory(bus_, scene.directory);
    const Geometry& c = scene.command;
    std::array<std::uint32_t, 6> target_syncs{};
    if (c[kSyncList])
        memory.read(c[kSyncList], target_syncs.data(), sizeof target_syncs);
    if ((memory.word(scene.context) & kSuspended) || !all_reached(memory, target_syncs, 2, 2) || !all_reached(memory, c, kTransferSyncs + 4, 2) ||
        !all_reached(memory, c, kSource, 2 * c[kSources]))
        return false;
    const std::uint64_t clocks = on_scene ? on_scene(memory, c) : 0;
    start(GpuPart::Pixels, clocks, [this, scene, target_syncs] { scene_done(scene, target_syncs); });
    return true;
}

void GpuQueues::scene_done(const Scene& scene, const std::array<std::uint32_t, 6>& target_syncs) {
    GpuMemory memory(bus_, scene.directory);
    const Geometry& c = scene.command;
    count(memory, target_syncs[4], target_syncs[5]);
    if (c[kControl] & kSignals)
        count(memory, c[kOrder + 2], c[kOrder + 3]);
    count(memory, c[kTransferSyncs + 6], c[kTransferSyncs + 7]);
    for (unsigned n = 0; n < c[kSources]; n++)
        count(memory, c[kSource + 4 * n], c[kSource + 4 * n + 1]);
    set_statuses(memory, c, kSceneStatus, c[kSceneStatuses]);
    const std::uint32_t target = c[kTarget], status_at = memory.word(target + 4 * kStatusAt);
    memory.set_word(status_at, memory.word(status_at) | 1);
    memory.set_word(target + 4 * kStatus, (memory.word(target + 4 * kStatus) & ~(kGeometryDone | kSkip)) | kComplete);
    memory.set_word(c[kTargets] + 4 * kTargetBusy, memory.word(c[kTargets] + 4 * kTargetBusy) + 1);
    if (!(c[kControl] & kKeepsLocks))
        memory.set_word(memory.word(c[kDetails] + 4 * 65), 0);
    if (target_syncs[0])
        memory.set_word(target_syncs[0], 0);
    if (on_done)
        on_done();
}

bool GpuQueues::run_transfer(const Context& context) {
    GpuMemory memory(bus_, context.directory);
    if (busy(GpuPart::Transfers) || (memory.word(context.at) & kSuspended))
        return false;
    std::array<std::uint32_t, 58> c{};
    memory.read(next(memory, context.at), c.data(), sizeof c);
    const unsigned sources = c[kTransferSources];
    check(sources <= kMostTransferSources, "a transfer with sources:", sources);
    check(c[kWords] <= kMostWords, "a transfer of words:", c[kWords]);
    check(c[kTransferStatuses] <= kMostTransferStatuses, "a transfer with statuses:", c[kTransferStatuses]);
    if (!all_reached(memory, c, kTransferSource, 2 * sources) || !all_reached(memory, c, kDestination, 6))
        return false;
    const std::uint64_t clocks = on_transfer ? on_transfer(memory, {c.begin() + kStream, c.begin() + kStream + c[kWords]}) : 0;
    start(GpuPart::Transfers, clocks, [this, c, at = context.at, directory = context.directory] {
        GpuMemory memory(bus_, directory);
        for (unsigned n = 0; n < c[kTransferSources]; n++)
            count(memory, c[kTransferSource + 4 * n], c[kTransferSource + 4 * n + 1]);
        for (const unsigned part : {kDestination, kForGeometry, kForScene})
            count(memory, c[part + 2], c[part + 3]);
        set_statuses(memory, c, kTransferStatus, c[kTransferStatuses]);
        take(memory, at, c[0]);
        if (on_done)
            on_done();
    });
    return true;
}

}  // namespace vitaemu
