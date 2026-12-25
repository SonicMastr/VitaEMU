// What a model holds while it rests, written down, and put back into a new one. A model has
// one function for both, state(State&), which goes through its values: so the two agree.
#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <stdexcept>
#include <type_traits>

#include "common/bytes.h"
#include "core/scheduler.h"

namespace vitaemu {

// It is in the middle of something that is not written down. Later it may not be.
struct NotAtRest : std::runtime_error {
    using std::runtime_error::runtime_error;
};

class State {
public:
    State() = default;             // writes down
    explicit State(ByteSpan from)  // puts back; `from` must outlive this
        : from_(from), reading_(true) {}
    bool reading() const { return reading_; }

    // An integer, a bool or an enumeration. Putting back throws FormatError at the end of the
    // bytes, and for a value that its type does not have.
    template <class T>
    void value(T& v) {
        static_assert(std::is_integral_v<T> || std::is_enum_v<T>);
        if (!reading_)
            return put(static_cast<std::uint64_t>(v), sizeof(T));
        const std::uint64_t got = get(sizeof(T));
        if constexpr (std::is_same_v<T, bool>)
            v = got > 1 ? throw FormatError("a kept state has a value that cannot be") : got != 0;
        else
            v = static_cast<T>(got);
    }
    template <class T>
    void value(std::optional<T>& v) {
        bool there = v.has_value();
        value(there);
        if (reading_)
            v = there ? std::optional<T>(T{}) : std::nullopt;
        if (there)
            value(*v);
    }
    void bytes(std::span<std::uint8_t> data);  // as many as there are now
    // Writing down throws NotAtRest(why) if it is not so.
    void rest(bool so, const char* why) const {
        if (!reading_ && !so)
            throw NotAtRest(why);
    }

    // The clock comes before its events. An event keeps its number, and so its place among
    // others for the same moment; `event` becomes 0 if it is over. The scheduler it is put
    // back into must be new.
    void scheduler(Scheduler& scheduler);
    void event(Scheduler& scheduler, std::uint64_t& event, std::function<void()> fn);
    // The last call. NotAtRest for an event that nobody wrote down, FormatError for bytes left over.
    void end(const Scheduler& scheduler) const;
    Bytes take() { return std::move(out_); }

private:
    void put(std::uint64_t value, std::size_t size);
    std::uint64_t get(std::size_t size);

    ByteSpan from_;
    bool reading_ = false;
    std::size_t at_ = 0, events_ = 0;
    Bytes out_;
};

}  // namespace vitaemu
