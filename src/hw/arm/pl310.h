// The PL310 level 2 cache controller as far as the boot loader sets it up. The settings are kept.
// Whoever has a level 2 cache is told of the operations; without one they have nothing to do.
// docs/hardware/arm-mpcore.md.
#pragma once

#include <cstdint>
#include <functional>
#include <map>

#include "core/device.h"

namespace vitaemu {

class Pl310 : public Device {  // 0x1A002000, size 0x1000
public:
    const char* name() const override { return "pl310"; }
    std::uint32_t read(Addr offset, unsigned size) override;
    void write(Addr offset, unsigned size, std::uint32_t value) override;
    void reset() override;
    bool on() const;

    // The cache behind it; all may be empty
    std::function<void(bool on)> on_control;
    std::function<void(std::uint32_t ways)> on_drop_ways;                 // by a bit for each
    std::function<void(std::uint32_t line)> on_drop_line, on_clean_line;  // by its physical address
    std::function<std::uint64_t(unsigned event)>
        count;  // how often it has happened: 1 to 15, as the registers have them

private:
    struct Counter {
        Addr of, event;  // registers
        std::uint64_t at = 0;
    };
    void settle(Counter& c);
    std::uint64_t so_far(const Counter& c) const;

    std::map<Addr, std::uint32_t> settings_;
    Counter counters_[2] = {{0x210, 0x208}, {0x20C, 0x204}};
};

}  // namespace vitaemu
