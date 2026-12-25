// How the cores of a media processor share the turn that the machine gives it.
#pragma once

#include <algorithm>
#include <cstdint>

#include "cpu/mep/mep.h"

namespace vitaemu {

// They run side by side, kStep instructions of one and then of the next, and begin anew after every
// kTurn: that is the turn the machine gives while others are awake. Longer ones are only for the
// host's sake and change nothing: a core that is the only one awake runs on, but what wakes another
// core or processor ends that where a step or a turn of the usual length would have ended.
class MepTurns {
public:
    static constexpr std::uint64_t kStep = 16, kTurn = 64;

    void begin(std::uint64_t count) { *this = MepTurns(count); }
    bool over() const { return done_ >= count_; }
    std::uint64_t done() const { return done_; }
    std::uint64_t left() const { return count_ - done_; }
    std::uint64_t step() const { return std::min({kStep, left(), kTurn - done_ % kTurn}); }
    // A run can go over the end of a step only from where steps of the full length begin.
    bool may_run_on() const { return done_ % kStep == 0; }
    // As far as the first step that begins at or after `count`.
    std::uint64_t left_until(std::uint64_t count) const { return std::min(left(), (std::min(count, left()) + kStep - 1) / kStep * kStep); }

    // Runs a core. The result is what it did of the last step; the steps before that are done.
    RunResult run(MepCpu& core, std::uint64_t count) {
        core_ = &core;
        RunResult r = core.run(count);
        core_ = nullptr;
        const std::uint64_t before = r.cycles ? (r.cycles - 1) / kStep * kStep : 0;
        done_ += before;
        r.cycles -= before;
        return r;
    }
    void pass(std::uint64_t count) { done_ += count; }

    const MepCpu* core() const { return core_; }  // the one that runs now
    // The whole steps that are over, with those of the core that runs.
    std::uint64_t passed() const { return done_ + (core_ ? core_->ran() / kStep * kStep : 0); }

    // From inside a run. Another core has something to do now:
    void end_step() {
        if (core_)
            core_->end_run_after(after(core_->ran(), kStep));
    }
    // and another processor:
    void end_turn() {
        if (!core_)
            return;
        count_ = std::min(count_, after(done_ + core_->ran(), kTurn));
        core_->end_run_after(count_ - done_);
    }

private:
    explicit MepTurns(std::uint64_t count) : count_(count) {}
    static std::uint64_t after(std::uint64_t n, std::uint64_t of) { return n / of * of + of; }

    std::uint64_t count_ = 0, done_ = 0;
    MepCpu* core_ = nullptr;

public:
    MepTurns() = default;
};

}  // namespace vitaemu
