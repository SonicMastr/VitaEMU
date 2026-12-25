#include "machine/adapter_driver.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <map>
#include <optional>

#include "machine/adapter_driver_code.h"

namespace vitaemu {
namespace {

constexpr std::size_t kInfoSize = 0x5C;  // the module's description; the table of what it exports is right behind it
constexpr std::size_t kMostModule = 0x10000;
// What the driver replaces, as the head of its image has them.
constexpr std::array<std::uint32_t, 8> kReplaced = {0x4EA579EF, 0xD0307849, 0x58654AA3, 0x329035EF,
                                                    0x0F86BEEA, 0x6EDE7DBA, 0x718BDFDE, 0xF997286B};
constexpr std::uint32_t kLast = 0xF997286B;      // of the module's exported functions
constexpr std::uint32_t kSlowMode = 0x491E25B5;  // reads one byte of the module's data
// What it calls: lock, unlock, delay, disable an interrupt, the slot's clock, is there a card, keep awake.
constexpr std::array<std::uint32_t, 7> kCalled = {0x70627F3A, 0xDB395782, 0x4B675D05, 0x180435EC, 0x64ABE589, 0x551EEE82, 0xEFD3C963};

class Module {
public:
    Module(std::span<std::uint8_t> memory, std::size_t info) : memory_(memory), info_(info) {}

    std::optional<Changed> put() {
        const std::uint32_t exports = word(info_ + 0x24), exports_end = word(info_ + 0x28), imports = word(info_ + 0x2C),
                            imports_end = word(info_ + 0x30);
        if (exports < kInfoSize || exports > kMostModule || exports - kInfoSize > info_ || exports_end < exports || imports < exports_end ||
            imports_end < imports || imports_end > kMostModule)
            return std::nullopt;
        start_ = info_ - (exports - kInfoSize);
        // The tables' pointers are virtual. One of them is to the library's name, which gives the difference.
        const std::size_t library = name_of_library();
        for (std::uint32_t at = exports; at < exports_end && library; at += 0x20)
            if (const std::uint32_t name = word(start_ + at + 0x14))
                base_ = name - static_cast<std::uint32_t>(library - start_);
        if (!base_ || base_ % 0x1000)
            return std::nullopt;
        for (std::uint32_t at = exports; at < exports_end; at += 0x20) {
            if ((half(start_ + at) & 0xFF) != 0x20)
                return std::nullopt;
            names(exports_, half(start_ + at + 6), word(start_ + at + 0x18), word(start_ + at + 0x1C));
        }
        for (std::uint32_t at = imports, size; at < imports_end; at += size) {
            size = half(start_ + at);
            if (size != 0x24 && size != 0x34)
                return std::nullopt;
            const std::size_t tables = start_ + at + (size == 0x24 ? 0x14 : 0x1C);
            names(imports_, half(start_ + at + 6), word(tables), word(tables + 4));
        }
        if (!sound_)
            return std::nullopt;

        const std::uint32_t data = slow_mode_byte();
        const std::uint32_t last = exported(kLast), room_at = (last + 8 + 7) & ~7u, room_end = base_ + exports - kInfoSize;
        if (!data || last < base_ || last >= room_end || room_at + sizeof kAdapterDriver > room_end)
            return std::nullopt;
        for (const auto& [name, at] : exports_)
            if ((at & ~1u) > last && at < room_end)
                return std::nullopt;
        std::array<std::uint32_t, std::size(kAdapterDriver)> code;
        std::copy(std::begin(kAdapterDriver), std::end(kAdapterDriver), code.begin());
        code[kReplaced.size()] = data - 0x5D;
        for (std::size_t i = 0; i < kCalled.size(); i++) {
            const auto it = imports_.find(kCalled[i]);
            if (it == imports_.end())
                return std::nullopt;
            code[kReplaced.size() + 1 + i] = it->second;
        }
        for (const std::uint32_t name : kReplaced)
            if (const std::uint32_t at = exported(name); at < base_ || at > last || at % 4)
                return std::nullopt;
        for (std::size_t i = 0; i < kReplaced.size(); i++) {
            const std::size_t at = here(exported(kReplaced[i]));
            const std::uint32_t jump[2] = {0xF000F8DF, room_at + code[i]};  // ldr.w pc, [pc]
            std::memcpy(&memory_[at], jump, sizeof jump);
        }
        std::memcpy(&memory_[here(room_at)], code.data(), sizeof code);
        return Changed{start_, exports - kInfoSize};
    }

private:
    std::uint32_t word(std::size_t at) {
        std::uint32_t value = 0;
        if (at + 4 > memory_.size())
            sound_ = false;
        else
            std::memcpy(&value, &memory_[at], 4);
        return value;
    }
    std::uint16_t half(std::size_t at) { return static_cast<std::uint16_t>(word(at)); }
    std::size_t here(std::uint32_t address) const { return start_ + (address - base_); }

    std::size_t name_of_library() const {
        static constexpr char kName[] = "SceMsifForDriver";
        const auto from = memory_.begin() + static_cast<std::ptrdiff_t>(start_), to = from + std::min(kMostModule, memory_.size() - start_);
        const auto it = std::search(from, to, std::begin(kName), std::end(kName));
        return it == to ? 0 : static_cast<std::size_t>(it - memory_.begin());
    }

    // A library's names (NIDs) and, in the same order, where they are.
    void names(std::map<std::uint32_t, std::uint32_t>& into, unsigned count, std::uint32_t name_table, std::uint32_t entry_table) {
        if (name_table - base_ > kMostModule || entry_table - base_ > kMostModule || count > 256) {
            sound_ = false;
            return;
        }
        for (unsigned i = 0; i < count; i++)
            into[word(here(name_table) + 4 * i)] = word(here(entry_table) + 4 * i);
    }
    std::uint32_t exported(std::uint32_t name) const {
        const auto it = exports_.find(name);
        return it == exports_.end() ? 0 : it->second & ~1u;
    }

    // movw r3, #low; movt r3, #high; ldrb.w r0, [r3, #0x5D]; bx lr
    std::uint32_t slow_mode_byte() {
        const std::uint32_t at = exported(kSlowMode);
        if (!at)
            return 0;
        const std::size_t code = here(at);
        const std::uint32_t low = word(code), high = word(code + 4);
        if ((low & 0x8F00FBF0) != 0x0300F240 || (high & 0x8F00FBF0) != 0x0300F2C0 || word(code + 8) != 0x005DF893 || half(code + 12) != 0x4770)
            return 0;
        const auto number = [](std::uint32_t op) { return (op & 0xF) << 12 | (op >> 10 & 1) << 11 | (op >> 28 & 7) << 8 | (op >> 16 & 0xFF); };
        return (number(high) << 16 | number(low)) + 0x5D;
    }

    std::span<std::uint8_t> memory_;
    std::size_t info_, start_ = 0;
    std::uint32_t base_ = 0;
    std::map<std::uint32_t, std::uint32_t> exports_, imports_;
    bool sound_ = true;
};

}  // namespace

std::vector<Changed> put_adapter_driver(std::span<std::uint8_t> memory) {
    static constexpr char kName[8] = "SceMsif";
    std::uint64_t name = 0;
    std::memcpy(&name, kName, 8);
    std::vector<Changed> all;
    for (std::size_t at = 4; at + kInfoSize <= memory.size(); at += 4) {
        std::uint64_t here = 0;
        std::memcpy(&here, &memory[at], 8);
        if (here != name)
            continue;
        if (const std::optional<Changed> changed = Module(memory, at - 4).put())
            all.push_back(*changed);
    }
    return all;
}

}  // namespace vitaemu
