// The console's chip for Wi-Fi and Bluetooth, Marvell's 88W878S: its processor, its memories and the blocks that its
// programs work, on a clock of its own. It begins in its ROM, of which it needs a copy; that takes the program which
// the kernel sends it. Whoever looks at the chip catches it up first. How far it goes: docs/STANDINS.md, 425 to 429.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "common/bytes.h"
#include "core/bus.h"
#include "core/diagnostics.h"
#include "core/scheduler.h"
#include "cpu/armv5/arm_v5.h"
#include "hw/board/radio_card.h"
#include "hw/usb/net_link.h"

namespace vitaemu {

class RadioChip final : public RadioCard {
public:
    static constexpr std::size_t kRomSize = 0x4'8000;
    // The console around it
    struct Console {
        Scheduler& scheduler;
        std::function<Picoseconds()> now;  // where the processor is that runs now
        std::function<void()> on_alarm_set;
        unsigned processor = 0;  // this chip's, for the diagnostics
    };

    // Off. `network` is behind the one access point in reach, which may have a password; none: there is no access
    // point. std::invalid_argument for a ROM of another size.
    RadioChip(Bytes rom, Diagnostics& diagnostics, Console console, NetLink* network = nullptr,
              const std::string& password = {});
    ~RadioChip() override;
    RadioChip(const RadioChip&) = delete;
    RadioChip(RadioChip&&) = delete;
    RadioChip& operator=(const RadioChip&) = delete;
    RadioChip& operator=(RadioChip&&) = delete;

    void set_power(bool on) override;
    bool command(unsigned index, std::uint32_t argument, Reply& reply) override;
    void take(ByteSpan data) override;

    std::uint64_t instructions() const;

    // For tests, which work the blocks without a program.
    Bus& bus();
    ArmV5& cpu();

private:
    struct Chip;

    void functions_reset() override;
    std::uint8_t describe(unsigned function, std::uint32_t at) const override;
    std::uint8_t read_register(unsigned function, std::uint32_t at) override;
    void write_register(unsigned function, std::uint32_t at, std::uint8_t value) override;
    Bytes read_port(unsigned function, std::uint32_t at, std::size_t size) override;
    void write_port(unsigned function, std::uint32_t at, ByteSpan data) override;
    bool asks(unsigned function) const override;

    void catch_up();
    void plan_turn();
    void turn();

    Console console_;
    std::unique_ptr<Chip> chip_;
    std::uint64_t turn_ = 0;  // the event for it, if there is one
    Picoseconds due_ = 0;
};

}  // namespace vitaemu
