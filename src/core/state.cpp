#include "core/state.h"

#include <algorithm>

namespace vitaemu {

void State::put(std::uint64_t value, std::size_t size) {
    for (std::size_t i = 0; i < size; ++i)
        out_.push_back(static_cast<std::uint8_t>(value >> 8 * i));
}

std::uint64_t State::get(std::size_t size) {
    const ByteSpan here = sub(from_, at_, size);
    at_ += size;
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < size; ++i)
        value |= std::uint64_t{here[i]} << 8 * i;
    return value;
}

void State::bytes(std::span<std::uint8_t> data) {
    std::uint64_t size = data.size();
    value(size);
    if (size != data.size())
        throw FormatError("a kept state has another size than what it is for");
    if (!reading_) {
        out_.insert(out_.end(), data.begin(), data.end());
        return;
    }
    const ByteSpan here = sub(from_, at_, data.size());
    std::copy(here.begin(), here.end(), data.begin());
    at_ += data.size();
}

void State::scheduler(Scheduler& scheduler) {
    Picoseconds now = scheduler.now();
    std::uint64_t next = scheduler.next_id();
    value(now);
    value(next);
    if (reading_)
        scheduler.begin_at(now, next);
}

void State::event(Scheduler& scheduler, std::uint64_t& event, std::function<void()> fn) {
    std::optional<Picoseconds> due = scheduler.due(event);
    value(due);
    if (!due) {
        if (reading_)
            event = 0;
        return;
    }
    ++events_;
    value(event);
    if (reading_ && !scheduler.put_back(event, *due, std::move(fn)))
        throw FormatError("a kept state has an event that cannot be");
}

void State::end(const Scheduler& scheduler) const {
    rest(events_ == scheduler.events(), "something is under way");
    if (reading_ && at_ != from_.size())
        throw FormatError("a kept state has more than belongs into it");
}

}  // namespace vitaemu
