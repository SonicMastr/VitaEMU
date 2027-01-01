// A check for programs that forget to clean or to drop their caches: what the caches and the memory of a console
// would have wherever that is not what everyone here sees, and who would have read it.
//
// ArmCaches says where each line goes, and this keeps its bytes. docs/hardware/cortex-a9.md, "Stale data".
#pragma once

#include <array>
#include <compare>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>

#include "core/bus.h"

namespace vitaemu {

class ArmCacheCheck {
public:
    static constexpr unsigned kCores = 4, kLine = 32;
    static constexpr std::uint32_t kAll = ~0u;  // the bytes of a line, by a bit for each

    enum class What : std::uint8_t {
        NotCleaned,   // from the memory, what a core has written and only the caches have
        NotDropped,   // from the caches, what somebody has written to the memory past them since
        Lost,         // what a core has written and then dropped before it was cleaned
        OldCode,      // code from before
        WrittenOver,  // a line went back to the memory over what somebody had written there past the caches
    };
    struct Who {
        std::string_view device;  // the source file that it is in, or nothing: a core
        unsigned core = 0;
        std::uint32_t pc = 0;
        auto operator<=>(const Who&) const = default;
    };
    struct Report {
        What what = What::NotCleaned;
        Who reader;         // of what is WrittenOver the one whose line it was
        Who writer;         // the last that is known to have written to the line, in the way that `what` is about
        Addr first = 0;     // the first byte that is not the same,
        unsigned size = 0;  // and how many there are in this line from there to the last
        std::string text() const;
    };
    // Which caches have a line.
    struct Where {
        bool data = false, shared = false;
        std::array<bool, kCores> code{};
    };

    // `bus` has the memory; what it maps is to stay where it is.
    explicit ArmCacheCheck(Bus& bus) : bus_(bus) {}

    std::function<void(const Report& report)> on_report;  // of each byte once

    // A core is about to write these bytes, and its first cache is to have them.
    void store(std::uint32_t line, std::uint32_t bytes, const Who& who);
    // Somebody is about to write to the memory itself. `via` the caches: whoever looks for data finds it then.
    void store_past(std::uint32_t line, std::uint32_t bytes, Via via, const Who& who, const Where& where);
    void load(std::uint32_t line, std::uint32_t bytes, const Who& who);
    void load_past(std::uint32_t line, std::uint32_t bytes, const Who& who);
    void run(std::uint32_t line, const Who& who);

    // The level 2 cache takes the line from the memory, and a first cache from there or, past it, from the memory.
    void to_shared(std::uint32_t line);
    void to_data(std::uint32_t line, bool shared);
    void to_code(unsigned core, std::uint32_t line, bool shared);
    // These bytes of the line in the first cache are what a core has written.
    void written(std::uint32_t line, std::uint32_t bytes);
    // It goes back from the first cache, to the level 2 cache or past it to the memory; and from that one.
    void data_back(std::uint32_t line, bool shared);
    void shared_back(std::uint32_t line);
    // It is gone from a cache; `where` it still is.
    void dropped(std::uint32_t line, const Where& where);

    bool knows(std::uint32_t line) const { return lines_.contains(line); }
    // Whether what the cache has may be something else: then each access is to be told.
    bool watches_data(std::uint32_t line) const;
    bool watches_code(unsigned core, std::uint32_t line) const;
    void forget() { lines_.clear(); }

private:
    // What one of them has, as far as it may not be what everyone sees.
    struct View {
        std::uint32_t own = 0;
        std::array<std::uint8_t, kLine> bytes{};
        void keep(std::uint32_t which, const std::uint8_t* now);
        std::uint32_t differs(const std::uint8_t* now) const;
    };
    struct Line {
        View data, shared, memory;
        std::array<View, kCores> code;
        Who by_core, past;
        std::uint32_t past_bytes = 0;  // that were written past the caches
        bool same() const;
    };
    Line* find(std::uint32_t line);
    const std::uint8_t* now(std::uint32_t line) { return bus_.ram(line * kLine, kLine); }
    void back(std::uint32_t line, const View& from, Line& l);
    void tell(What what, std::uint32_t line, std::uint32_t bytes, const Who& reader, const Who& writer) const;

    Bus& bus_;
    std::unordered_map<std::uint32_t, Line> lines_;  // by physical address / kLine
};

}  // namespace vitaemu
