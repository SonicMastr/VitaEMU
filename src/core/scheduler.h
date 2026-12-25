// The machine's one clock, in picoseconds, and its timed events. No host time enters.
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <utility>

namespace vitaemu {

using Picoseconds = std::uint64_t;

class Scheduler {
public:
    Picoseconds now() const { return now_; }
    // Moves the clock forward, firing every event that falls due, in time order and,
    // for equal times, in the order they were scheduled. An event may schedule others.
    void advance(Picoseconds dt) {
        if (now_ + dt < next_)
            now_ += dt;
        else
            fire(now_ + dt);
    }
    std::uint64_t schedule(Picoseconds delay, std::function<void()> fn);  // returns an id for cancel
    void cancel(std::uint64_t id);
    Picoseconds until_next_event() const {  // UINT64_MAX if there is none
        return next_ == UINT64_MAX ? UINT64_MAX : next_ > now_ ? next_ - now_ : 0;
    }

    // For core/state.h. begin_at and put_back are for a scheduler that nobody has used yet:
    // std::logic_error if it has, and false for an event that is over or was never scheduled.
    std::uint64_t next_id() const { return next_id_; }
    std::size_t events() const { return events_.size(); }
    std::optional<Picoseconds> due(std::uint64_t id) const;  // none: it is over
    void begin_at(Picoseconds now, std::uint64_t next_id);
    bool put_back(std::uint64_t id, Picoseconds due, std::function<void()> fn);

private:
    void fire(Picoseconds end);
    void look();

    Picoseconds now_ = 0;
    Picoseconds next_ = UINT64_MAX;  // when the first event is due; asked for at every turn of a processor
    std::uint64_t next_id_ = 1;
    std::map<std::pair<Picoseconds, std::uint64_t>, std::function<void()>> events_;
};

}  // namespace vitaemu
