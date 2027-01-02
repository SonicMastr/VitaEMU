// An 8051's two timers and its interrupt controller, with the registers that they have among the special function
// registers: TCON, TMOD, TL0, TL1, TH0, TH1, IE and IP. After Intel's MCS-51 Hardware Description.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <utility>

#include "core/device.h"
#include "cpu/mcs51/mcs51.h"

namespace vitaemu {

class Mcs51Timers final : public Device, public Mcs51InterruptController {
public:
    // `now`: the processor's clock. What is not one of its registers goes to `others`.
    Mcs51Timers(std::function<std::uint64_t()> now, Device& others) : now_(std::move(now)), others_(others) {}

    const char* name() const override { return "8051 timers"; }
    std::uint32_t read(Addr offset, unsigned size) override;
    void write(Addr offset, unsigned size, std::uint32_t value) override;
    void reset() override;

    std::optional<Mcs51Interrupt> highest() override;
    void accept(std::uint16_t vector) override;
    void set_line(unsigned n, bool active);         // INT0 or INT1
    std::optional<std::uint64_t> until_overflow();  // cycles, if a timer runs

private:
    static constexpr unsigned kTimers = 2;
    struct Timer {
        std::uint8_t low = 0, high = 0;
    };

    void catch_up();
    bool runs(unsigned n) const;
    unsigned mode(unsigned n) const { return mode_ >> (4 * n) & 3; }
    std::uint64_t left(unsigned n) const;  // until it overflows
    void count(unsigned n, std::uint64_t cycles);

    std::function<std::uint64_t()> now_;
    Device& others_;
    std::uint64_t seen_ = 0;  // what of `now` is counted
    std::array<Timer, kTimers> timers_;
    std::array<bool, 2> active_{};  // the lines
    std::uint8_t control_ = 0, mode_ = 0, enabled_ = 0, urgent_ = 0;
};

}  // namespace vitaemu
