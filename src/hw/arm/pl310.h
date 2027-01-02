// The PL310 level 2 cache controller. The settings are kept. Whoever has a level 2 cache is told of the operations;
// without one they have nothing to do. docs/hardware/arm-mpcore.md.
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
    void report() const;  // tells the cache behind it how it is set

    // The cache behind it; all may be empty
    std::function<void(bool on)> on_control;
    std::function<void(std::uint32_t data, std::uint32_t code)> on_lock;  // ways that nothing new goes to
    std::function<void(std::uint32_t ways)> on_drop_ways, on_clean_ways;  // by a bit for each
    std::function<void(std::uint32_t line)> on_drop_line, on_clean_line;  // by its physical address
    std::function<void(unsigned set, unsigned way)> on_drop_entry, on_clean_entry;
    std::function<std::uint64_t(unsigned event)>
        count;  // how often it has happened: 1 to 15, as the registers have them

private:
    struct Counter {
        Addr of, event;  // registers
        std::uint64_t at = 0;
    };
    struct Operation;
    static const Operation* operation(Addr offset);
    void operate(const Operation& operation, std::uint32_t value) const;
    void settle();
    void settle(Counter& c);
    std::uint64_t so_far(const Counter& c) const;
    std::uint32_t setting(Addr offset) const;

    std::map<Addr, std::uint32_t> settings_;
    Counter counters_[2] = {{0x210, 0x208}, {0x20C, 0x204}};
};

}  // namespace vitaemu
