#include "hw/radio/radio_controller.h"

#include <algorithm>
#include <utility>

namespace vitaemu {

namespace {
constexpr Picoseconds kCycle = 100'000;    // a machine cycle
constexpr Picoseconds kTurn = 20'000'000;  // so long it may be behind, unless somebody looks at it
constexpr unsigned kEachTime = 2;          // bytes of an upload

constexpr std::uint8_t low(std::uint16_t value) { return static_cast<std::uint8_t>(value); }
constexpr std::uint8_t high(std::uint16_t value) { return static_cast<std::uint8_t>(value >> 8); }
}  // namespace

RadioUpload::State RadioUpload::take(std::uint16_t offset, std::uint16_t value, std::span<std::uint8_t> into) {
    if (left_ == 0u) {
        left_.reset();
        return value == sum_ ? State::Right : State::Wrong;
    }
    if (!left_) {
        left_ = value;
        sum_ = 0;
    } else {
        if (offset + 1u < into.size()) {
            into[offset] = low(value);
            into[offset + 1] = high(value);
        }
        *left_ -= std::min(*left_, kEachTime);
    }
    sum_ = static_cast<std::uint16_t>(sum_ + low(value) + high(value));
    return State::Comes;
}

RadioController::RadioController(RadioWires& wires, Device& radio)
    : wires_(wires), timers_([this] { return cpu_.now(); }, radio), cpu_(program_, timers_, wires.diag) {
    cpu_.set_interrupts(&timers_);
}

void RadioController::start() {
    cpu_.reset();
    timers_.reset();
    runs_ = true;
    since_ = wires_.now();
    plan();
}

void RadioController::stop() {
    runs_ = false;
    wires_.scheduler.cancel(std::exchange(turn_, 0));
}

void RadioController::catch_up() {
    if (!runs_)
        return;
    const std::uint64_t due = (wires_.now() - since_) / kCycle;
    while (cpu_.now() < due && !wires_.diag.stopped()) {
        if (cpu_.run(due - cpu_.now()).reason == StopReason::Sleep && cpu_.now() < due) {
            const std::uint64_t rest = due - cpu_.now();
            cpu_.pass(std::min(rest, timers_.until_overflow().value_or(rest)));
        }
    }
}

void RadioController::set_interrupt(bool active) {
    timers_.set_line(0, active);
    plan();
}

void RadioController::plan() {
    if (turn_ || !runs_ || (cpu_.sleeping() && !timers_.until_overflow() && !timers_.highest()))
        return;
    turn_ = wires_.later(kTurn, [this] {
        turn_ = 0;
        catch_up();
        plan();
    });
}

}  // namespace vitaemu
