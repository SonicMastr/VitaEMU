#include "core/scheduler.h"

#include <stdexcept>

namespace vitaemu {

std::uint64_t Scheduler::schedule(Picoseconds delay, std::function<void()> fn) {
    const std::uint64_t id = next_id_++;
    events_.emplace(std::make_pair(now_ + delay, id), std::move(fn));
    look();
    return id;
}

void Scheduler::cancel(std::uint64_t id) {
    for (auto it = events_.begin(); it != events_.end(); ++it)
        if (it->first.second == id) {
            events_.erase(it);
            look();
            return;
        }
}

std::optional<Picoseconds> Scheduler::due(std::uint64_t id) const {
    for (const auto& [key, fn] : events_)
        if (key.second == id)
            return key.first;
    return std::nullopt;
}

void Scheduler::begin_at(Picoseconds now, std::uint64_t next_id) {
    if (now_ || next_id_ != 1)
        throw std::logic_error("Scheduler: it is in use");
    now_ = now;
    next_id_ = next_id;
}

bool Scheduler::put_back(std::uint64_t id, Picoseconds due, std::function<void()> fn) {
    if (!id || id >= next_id_ || due < now_ || this->due(id))
        return false;
    events_.emplace(std::make_pair(due, id), std::move(fn));
    look();
    return true;
}

void Scheduler::look() { next_ = events_.empty() ? UINT64_MAX : events_.begin()->first.first; }

void Scheduler::fire(Picoseconds end) {
    while (!events_.empty() && events_.begin()->first.first <= end) {
        auto node = events_.extract(events_.begin());
        look();
        now_ = node.key().first;  // an event sees the time it was due at
        node.mapped()();
    }
    now_ = end;
}

}  // namespace vitaemu
