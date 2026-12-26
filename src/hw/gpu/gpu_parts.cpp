#include "hw/gpu/gpu_parts.h"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace vitaemu {

void GpuParts::reset() {
    for (Part& part : parts_) {
        if (part.event)
            scheduler_.cancel(part.event);
        part = {};
    }
}

void GpuParts::set_clock(std::uint64_t hz) {
    count();
    clock_ = 1'000'000'000'000 / hz;
    plan();
}

void GpuParts::begin(GpuPart which, std::uint64_t clocks, std::function<void()> end) {
    Part& part = parts_[static_cast<unsigned>(which)];
    if (part.end)
        throw std::logic_error("a part of the GPU has something to do already");
    count();
    part.left = clocks;
    part.done = 0;
    part.since = now_();
    part.end = std::move(end);
    plan();
}

void GpuParts::count() {
    const Picoseconds now = now_();
    for (Part& part : parts_) {
        if (!part.end)
            continue;
        if (!part.clock) {
            part.since = now;
            continue;
        }
        const std::uint64_t clocks = now > part.since ? std::min((now - part.since) / part.clock, part.left) : 0;
        part.left -= clocks;
        part.done += clocks;
        part.since += clocks * part.clock;
    }
}

void GpuParts::plan() {
    const bool pixels = static_cast<bool>(parts_[static_cast<unsigned>(GpuPart::Pixels)].end);
    for (unsigned n = 0; n < parts_.size(); n++) {
        Part& part = parts_[n];
        if (part.event)
            scheduler_.cancel(std::exchange(part.event, 0));
        if (!part.end)
            continue;
        std::uint64_t until = part.left;
        part.clock = clock_;
        if (pixels && n == static_cast<unsigned>(GpuPart::Transfers))
            part.clock *= 2;
        if (pixels && n == static_cast<unsigned>(GpuPart::Geometry) && part.left) {
            until = part.done < kAhead ? std::min(part.left, kAhead - part.done) : 0;
            if (!until) {
                part.clock = 0;
                continue;
            }
        }
        const Picoseconds due = part.since + until * part.clock;
        part.event = scheduler_.schedule(due > scheduler_.now() ? due - scheduler_.now() : 0, [this, n] { look(n); });
    }
}

void GpuParts::look(unsigned n) {
    Part& part = parts_[n];
    part.event = 0;
    count();
    const std::function<void()> end = part.left ? nullptr : std::exchange(part.end, nullptr);
    plan();
    if (end)
        end();
}

}  // namespace vitaemu
