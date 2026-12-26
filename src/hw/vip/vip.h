// The VIP, the decoder of H.264: two MeP cores, which count bytes from the other end, and the
// units they drive (docs/hardware/vip.md). The device it is, is its words of the mailbox, as the
// ARM has them.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

#include "core/bus.h"
#include "core/cpu.h"
#include "core/device.h"
#include "core/diagnostics.h"
#include "cpu/mep/mep_turns.h"

namespace vitaemu {

// Pervasive2's registers, as the ARM's driver writes them before it lets the cores go.
struct VipWindows {
    Addr image = 0;                 // 1 MiB, at 0x00800000 and at 0
    std::array<Addr, 2> work = {};  // the two spaces of the work memory
};

class Vip : public Device {
public:
    static constexpr unsigned kCores = 2;
    static constexpr std::uint64_t kClockHz = 222'000'000;
    // The clocks that 16 instructions take on average, with what the cores wait for: measured on a dev
    // kit (docs/hardware/vip.md, "Time").
    static constexpr std::uint64_t kClocksOf16 = 28;
    struct Memory {
        Addr base = 0;
        std::shared_ptr<Ram> ram;
    };

    // `memory` is what there is at physical addresses. `first_processor` is the cores' number
    // for diagnostics, of two.
    Vip(std::vector<Memory> memory, Diagnostics& diag, unsigned first_processor);
    ~Vip() override;

    std::function<VipWindows()> windows;                          // asked for as the cores are let go
    std::function<void(unsigned core, bool level)> on_interrupt;  // to the ARM
    std::function<void()> on_work;                                // the cores have something to do
    std::function<std::uint64_t()> clock;                         // the time as a turn begins, in instructions at kClockHz

    void hold(bool held);  // in reset
    bool held() const { return !running_; }

    // One turn: both cores run up to `count` instructions, side by side.
    RunResult run(std::uint64_t count);
    bool stays_asleep() const;
    std::uint64_t instructions() const { return instructions_ + turns_.passed(); }
    void end_turn() { turns_.end_turn(); }  // from inside `run`: another processor has something to do
    std::uint32_t pc(unsigned core) const;

    // Eight words, 1000 apart, that one of the ARM and the cores can have: who reads 0 has it, and
    // gives it back by writing 0.
    std::shared_ptr<Device> locks() const { return locks_; }

    const char* name() const override { return "the VIP's mailbox"; }
    std::uint32_t read(Addr offset, unsigned size) override;
    void write(Addr offset, unsigned size, std::uint32_t value) override;
    void reset() override { hold(true); }

private:
    struct Core;
    class Mailbox;
    class TurnedView;

    void set_from(unsigned core, std::uint32_t value);
    void taken(unsigned core, std::uint32_t bits);  // of what the ARM told it

    std::vector<Memory> memory_;
    Diagnostics& diag_;
    unsigned first_processor_;
    std::shared_ptr<Device> locks_;
    std::unique_ptr<std::array<std::unique_ptr<Core>, kCores>> running_;
    std::array<std::uint32_t, kCores> from_ = {}, to_ = {};
    std::uint64_t instructions_ = 0;  // before this turn
    MepTurns turns_;
};

}  // namespace vitaemu
