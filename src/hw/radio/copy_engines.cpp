#include "hw/radio/copy_engines.h"

#include <algorithm>

#include "common/numbers.h"

namespace vitaemu {

namespace {
enum Register : Addr {  // two of each, one behind the other
    kLength = 0x00,
    kSource = 0x10,
    kDestination = 0x20,
    kConfig = 0x30,
    kControl = 0x40,
    kStatus = 0xA0,
};
constexpr std::uint32_t kGo = 1u << 12, kStop = 1u << 20;
constexpr unsigned kSourceWay = 2, kDestinationWay = 4, kUnit = 6;  // where the control register has them
constexpr std::uint32_t kUpwards = 0, kDownwards = 1;
constexpr std::uint32_t kBytes = 5, kLines = 7;  // what it moves at a time: 1 or 32
}  // namespace

std::uint32_t& CopyEngines::reg(Addr offset, unsigned size) {
    if (size == 4 && offset % 4 == 0 && (offset & 0xF) / 4 < kEngines) {
        Engine& engine = engines_[(offset & 0xF) / 4];
        switch (offset & ~0xFu) {
        case kLength: return engine.length;
        case kSource: return engine.source;
        case kDestination: return engine.destination;
        case kConfig: return engine.config;
        case kControl: return engine.control;
        case kStatus: return engine.status;
        default: break;
        }
    }
    throw UnmappedOffset(name(), offset);
}

std::uint32_t CopyEngines::read(Addr offset, unsigned size) { return reg(offset, size); }

void CopyEngines::write(Addr offset, unsigned size, std::uint32_t value) {
    std::uint32_t& kept = reg(offset, size);
    kept = value;
    if ((offset & ~0xFu) != kControl)
        return;
    if (value & kStop) {
        kept = 0;
    } else if (value & kGo) {
        start(engines_[(offset & 0xF) / 4]);
    }
}

// Downwards, the addresses are those of the first piece that is moved, which is the last one in memory.
void CopyEngines::start(Engine& engine) {
    const std::uint32_t way = engine.control >> kSourceWay & 3;
    const std::uint32_t unit_code = engine.control >> kUnit & 7;
    if (way != (engine.control >> kDestinationWay & 3) || way > kDownwards || engine.config ||
        (unit_code != kBytes && unit_code != kLines)) {
        diag_.stop("radio chip", "a copy with the settings " + hex_number(engine.control) + " and " +
                                     hex_number(engine.config) + " is not modelled");
        return;
    }
    const std::uint32_t unit = unit_code == kLines ? 32 : 1;
    std::array<std::uint8_t, 32> piece{};
    while (engine.length) {
        const std::uint32_t size = std::min(unit, engine.length);
        const std::span<std::uint8_t> data = std::span(piece).first(size);
        if (!bus_.read_block(engine.source, data) || !bus_.write_block(engine.destination, data)) {
            diag_.stop("radio chip", "a copy from " + hex_number(engine.source) + " to " +
                                         hex_number(engine.destination) + ", which is not memory");
            return;
        }
        engine.length -= size;
        engine.source += way == kUpwards ? size : 0 - unit;
        engine.destination += way == kUpwards ? size : 0 - unit;
    }
    engine.control &= ~kGo;
}

}  // namespace vitaemu
