// Venezia, the media processor: eight MeP cores that run the firmware the ARM loads for
// them (docs/hardware/venezia.md). The device it is, is its doorbells, as the ARM has them.
#pragma once

#include <array>
#include <functional>
#include <memory>

#include "core/bus.h"
#include "core/cpu.h"
#include "core/device.h"
#include "core/diagnostics.h"
#include "cpu/mep/mep_turns.h"

namespace vitaemu {

// Where the cores see what of the memory: pervasive2's registers, as the ARM's driver
// writes them before it lets the cores go.
struct VeneziaWindows {
    Addr image = 0;                         // at 0x00800000, 8 MiB
    std::array<Addr, 4> public_memory = {};  // at 0xC0000000, 128 MiB each
    std::array<Addr, 4> uncached = {};       // at 0xF0000000, 32 MiB each
};

class Venezia : public Device {
public:
    static constexpr unsigned kCores = 8, kSlots = 16;
    // The clocks that 16 instructions or bundles take on average, with what waits for the caches and for
    // results: measured on a dev kit (docs/hardware/venezia.md, "Time").
    static constexpr std::uint64_t kClocksOf16 = 21;
    struct Memory {
        Addr base = 0;
        std::shared_ptr<Ram> ram;
    };

    // `memory` is what there is at physical addresses. `first_processor` is the cores'
    // number for diagnostics, of eight in a row.
    Venezia(std::vector<Memory> memory, Diagnostics& diag, unsigned first_processor);
    ~Venezia() override;

    std::function<VeneziaWindows()> windows;                      // asked for as the cores are let go
    std::function<void(unsigned slot, bool level)> on_interrupt;  // to the ARM
    std::function<void()> on_work;                                // the ARM gave the cores something to do

    std::function<std::uint64_t()> clock;                         // the time as a turn begins, in instructions of a core

    // Held in reset, they do nothing; let go, all begin at the start of the image.
    void hold(bool held);
    bool held() const { return !running_; }

    // One turn: every core that is awake runs up to `count` instructions, side by side.
    // The result's cycles are the time that takes, in instructions of one core.
    RunResult run(std::uint64_t count);
    bool stays_asleep() const;                                    // all of them, and nothing would wake one
    std::uint64_t instructions() const { return instructions_ + turns_.passed(); }  // in the same measure
    void end_turn() { turns_.end_turn(); }  // from inside `run`: another processor has something to do

    const char* name() const override { return "venezia's doorbells"; }
    std::uint32_t read(Addr offset, unsigned size) override;
    void write(Addr offset, unsigned size, std::uint32_t value) override;
    void reset() override { hold(true); }

private:
    struct Cores;
    class Bells;
    class Calls;
    class Locks;

    void set_ring(unsigned slot, std::uint32_t value);
    void set_back(unsigned slot, std::uint32_t value);

    std::vector<Memory> memory_;
    Diagnostics& diag_;
    unsigned first_processor_;
    std::shared_ptr<Ram> work_;
    std::unique_ptr<Cores> running_;
    std::array<std::uint32_t, kSlots> ring_ = {}, back_ = {};
    std::uint64_t instructions_ = 0;  // before this turn
    MepTurns turns_;
    std::uint64_t turn_began_ = 0;    // the time as the count of the core that runs now was 0
};

}  // namespace vitaemu
