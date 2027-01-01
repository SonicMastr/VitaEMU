#include "cpu/arm/arm_cache_check.h"

#include <algorithm>
#include <bit>
#include <filesystem>
#include <format>
#include <utility>

namespace vitaemu {

namespace {
std::string name(const ArmCacheCheck::Who& who) {
    if (who.device.empty())
        return std::format("core {} at pc 0x{:08x}", who.core, who.pc);
    return std::filesystem::path(who.device).stem().string();
}
}  // namespace

std::string ArmCacheCheck::Report::text() const {
    const std::string bytes = std::format("0x{:08x} ({} bytes)", first, size);
    switch (what) {
    case What::NotCleaned:
        return std::format("{} reads {} from the memory, but what {} wrote there is still in the caches", name(reader),
                           bytes, name(writer));
    case What::NotDropped:
        return std::format("{} reads {} from its caches, from before {} wrote there", name(reader), bytes,
                           name(writer));
    case What::Lost:
        return std::format("{} reads {}, where what {} wrote was dropped before it was cleaned", name(reader), bytes,
                           name(writer));
    case What::OldCode:
        return std::format("{} runs the code at {} from before {} wrote there", name(reader), bytes, name(writer));
    case What::WrittenOver:
        return std::format("the line at {} that {} wrote to went back to the memory over what {} wrote there", bytes,
                           name(reader), name(writer));
    }
    return {};
}

void ArmCacheCheck::View::keep(std::uint32_t which, const std::uint8_t* now) {
    for (std::uint32_t v = which & ~own; v; v &= v - 1) {
        const int n = std::countr_zero(v);
        bytes[n] = now[n];
    }
    own |= which;
}

std::uint32_t ArmCacheCheck::View::differs(const std::uint8_t* now) const {
    std::uint32_t which = 0;
    for (std::uint32_t v = own; v; v &= v - 1) {
        const int n = std::countr_zero(v);
        which |= std::uint32_t{bytes[n] != now[n]} << n;
    }
    return which;
}

bool ArmCacheCheck::Line::same() const {
    return !data.own && !shared.own && !memory.own && std::ranges::none_of(code, &View::own);
}

ArmCacheCheck::Line* ArmCacheCheck::find(std::uint32_t line) {
    const auto it = lines_.find(line);
    return it == lines_.end() ? nullptr : &it->second;
}

void ArmCacheCheck::tell(What what, std::uint32_t line, std::uint32_t bytes, const Who& reader,
                         const Who& writer) const {
    if (!bytes || !on_report)
        return;
    const auto first = static_cast<unsigned>(std::countr_zero(bytes));
    const auto end = static_cast<unsigned>(std::bit_width(bytes));
    on_report({what, reader, writer, line * kLine + first, end - first});
}

void ArmCacheCheck::store(std::uint32_t line, std::uint32_t bytes, const Who& who) {
    const std::uint8_t* const before = now(line);
    if (!before)
        return;
    Line& l = lines_[line];
    l.shared.keep(kAll, before);
    l.memory.keep(kAll, before);
    for (View& code : l.code)
        code.keep(kAll, before);
    l.data.own &= ~bytes;
    l.past_bytes &= ~bytes;
    l.by_core = who;
}

void ArmCacheCheck::store_past(std::uint32_t line, std::uint32_t bytes, Via via, const Who& who, const Where& where) {
    const std::uint8_t* const before = now(line);
    const bool cached = where.data || where.shared || std::ranges::count(where.code, true) != 0;
    if (!before || (!cached && !knows(line)))
        return;
    Line& l = lines_[line];
    for (const auto& [there, view] : {std::pair(where.data, &l.data), std::pair(where.shared, &l.shared)}) {
        if (via == Via::Caches) {
            view->own &= ~bytes;
        } else if (there) {
            view->keep(bytes, before);
        }
    }
    for (unsigned n = 0; n < kCores; n++) {
        if (where.code[n])
            l.code[n].keep(bytes, before);
    }
    l.memory.own &= ~bytes;
    l.past_bytes |= bytes;
    l.past = who;
    if (l.same())
        lines_.erase(line);
}

void ArmCacheCheck::load(std::uint32_t line, std::uint32_t bytes, const Who& who) {
    Line* const l = find(line);
    if (!l || !(l->data.own & bytes))
        return;
    const std::uint32_t other = l->data.differs(now(line)) & bytes;
    l->data.own &= ~bytes;
    tell(What::NotDropped, line, other & l->past_bytes, who, l->past);
    tell(What::Lost, line, other & ~l->past_bytes, who, l->by_core);
}

void ArmCacheCheck::load_past(std::uint32_t line, std::uint32_t bytes, const Who& who) {
    Line* const l = find(line);
    if (!l || !(l->memory.own & bytes))
        return;
    const std::uint32_t other = l->memory.differs(now(line)) & bytes;
    l->memory.own &= ~other;
    tell(What::NotCleaned, line, other, who, l->by_core);
}

void ArmCacheCheck::run(std::uint32_t line, const Who& who) {
    Line* const l = find(line);
    if (!l || !l->code[who.core].own)
        return;
    View& code = l->code[who.core];
    const std::uint32_t other = code.differs(now(line));
    code.own &= ~other;
    tell(What::OldCode, line, other, who, other & l->past_bytes ? l->past : l->by_core);
}

void ArmCacheCheck::to_shared(std::uint32_t line) {
    if (Line* const l = find(line))
        l->shared = l->memory;
}

void ArmCacheCheck::to_data(std::uint32_t line, bool shared) {
    if (Line* const l = find(line))
        l->data = shared ? l->shared : l->memory;
}

void ArmCacheCheck::to_code(unsigned core, std::uint32_t line, bool shared) {
    if (Line* const l = find(line))
        l->code[core] = shared ? l->shared : l->memory;
}

void ArmCacheCheck::written(std::uint32_t line, std::uint32_t bytes) {
    if (Line* const l = find(line))
        l->data.own &= ~bytes;
}

void ArmCacheCheck::back(std::uint32_t line, const View& from, Line& l) {
    const std::uint8_t* const seen = now(line);
    const std::uint32_t before = l.memory.differs(seen);
    l.memory = from;
    const std::uint32_t over = l.memory.differs(seen) & ~before & l.past_bytes;
    l.memory.own &= ~over;  // it is told now, and not once more when somebody reads it
    tell(What::WrittenOver, line, over, l.by_core, l.past);
}

void ArmCacheCheck::data_back(std::uint32_t line, bool shared) {
    Line* const l = find(line);
    if (!l)
        return;
    if (shared) {
        l->shared = l->data;
    } else {
        back(line, l->data, *l);
    }
}

void ArmCacheCheck::shared_back(std::uint32_t line) {
    if (Line* const l = find(line))
        back(line, l->shared, *l);
}

void ArmCacheCheck::dropped(std::uint32_t line, const Where& where) {
    Line* const l = find(line);
    if (!l)
        return;
    if (!where.data)
        l->data.own = 0;
    if (!where.shared)
        l->shared.own = 0;
    for (unsigned n = 0; n < kCores; n++) {
        if (!where.code[n])
            l->code[n].own = 0;
    }
    if (where.data)  // a core may go on writing to it untold
        return;
    const std::uint8_t* const seen = now(line);
    for (View* const view : {&l->shared, &l->memory})
        view->own = view->differs(seen);
    for (View& code : l->code)
        code.own = code.differs(seen);
    if (l->same())
        lines_.erase(line);
}

bool ArmCacheCheck::watches_data(std::uint32_t line) const {
    const auto it = lines_.find(line);
    return it != lines_.end() && it->second.data.own;
}

bool ArmCacheCheck::watches_code(unsigned core, std::uint32_t line) const {
    const auto it = lines_.find(line);
    return it != lines_.end() && it->second.code[core].own;
}

}  // namespace vitaemu
