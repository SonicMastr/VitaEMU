// What a block of the radio chip has of the chip around it.
#pragma once

#include <cstdint>
#include <functional>

#include "core/diagnostics.h"
#include "core/scheduler.h"

namespace vitaemu {

// Lines of the chip's interrupt controller.
enum class RadioLine : std::uint8_t { Timer0 = 4, Card = 8, Mac = 10, Cipher = 17, BluetoothLink = 21, Fatal = 23 };

struct RadioWires {
    Diagnostics& diag;
    Scheduler& scheduler;
    std::function<Picoseconds()> now;  // where the processor is; the scheduler follows it
    std::function<void(unsigned line, bool level)> irq;
    std::function<void()> look;  // the processor shall stop and see what has changed

    // An event, counted from `now`.
    std::uint64_t later(Picoseconds delay, std::function<void()> event) {
        const std::uint64_t id = scheduler.schedule(delay + now() - scheduler.now(), std::move(event));
        look();
        return id;
    }
};

}  // namespace vitaemu
