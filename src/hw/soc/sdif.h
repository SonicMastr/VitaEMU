// The SD host controller (SDIF) in front of the eMMC, to the extent the loaders and the
// kernel drive it: commands and responses, data both ways by PIO and ADMA2, status bits
// that are cleared by writing ones, and an interrupt. Commands finish at once; data take their
// time where there is a clock to take it from (take_time). docs/hardware/sdif-emmc.md.
#pragma once

#include <array>
#include <cstdint>
#include <deque>
#include <functional>
#include <utility>
#include <vector>

#include "core/bus.h"
#include "core/device.h"
#include "core/diagnostics.h"
#include "core/scheduler.h"
#include "hw/emmc/sdif_card.h"

namespace vitaemu {

class Sdif : public Device {  // 0xE0B00000 (the eMMC), 0xE0C00000, 0xE0C10000; size 0x100
public:
    // `name` is a literal: there are three of these.
    Sdif(Bus& bus, Diagnostics& diag, const char* name = "sdif0");
    void attach(SdifCard* card) { card_ = card; }
    void card_interrupt(bool level);  // that an SDIO card asks for with a data line, for as long as it does
    std::function<void(bool)> on_interrupt;
    // From now on data are only there after the time that the card and the bus need for them.
    // `now` is where the machine is inside its slice, which `scheduler` learns at the end;
    // `alarm_set`: an event was scheduled. Without this all is done at once.
    void take_time(Scheduler& scheduler, std::function<Picoseconds()> now, std::function<void()> alarm_set);
    // With that, a command and its answer take the time of their bits too.
    void time_commands() { timed_commands_ = true; }

    const char* name() const override { return name_; }
    std::uint32_t read(Addr offset, unsigned size) override;
    void write(Addr offset, unsigned size, std::uint32_t value) override;
    void reset() override;

    std::uint64_t commands_run() const { return commands_; }

private:
    void run_command(std::uint16_t command);
    using Parts = std::vector<std::pair<Addr, std::size_t>>;
    bool adma_parts(std::size_t size, Parts& parts);
    Picoseconds on_the_bus(std::size_t size) const;
    Picoseconds clocks(std::uint64_t n) const;  // of the card's clock
    std::uint64_t schedule(Picoseconds time, std::function<void()> then);
    void finish_after(Picoseconds time, bool to_card, std::uint16_t status);
    void answer_after(Picoseconds time, std::function<void()> then);
    void give_up_data();
    void raise(std::uint16_t normal, std::uint16_t errors = 0);
    void line();
    void access(Addr offset, unsigned size, std::uint32_t value);

    Bus& bus_;
    Diagnostics& diag_;
    const char* name_;
    SdifCard* card_ = nullptr;
    bool card_asks_ = false;

    std::uint16_t block_size_ = 0, block_count_ = 0, transfer_mode_ = 0, last_command_ = 0;
    std::uint32_t argument_ = 0, adma_address_ = 0;
    std::array<std::uint32_t, 4> response_{};
    std::uint8_t host_control_ = 0, power_ = 0, timeout_ = 0;
    std::uint16_t clock_ = 0;
    std::uint16_t normal_status_ = 0, error_status_ = 0;
    std::array<std::uint16_t, 4> enables_{};  // 0x34, 0x36, 0x38, 0x3A
    std::deque<std::uint8_t> fifo_;           // PIO data the guest has yet to read
    std::size_t fifo_block_left_ = 0;         // bytes of the present block still in it
    Bytes outgoing_;                          // PIO data for the card
    std::size_t outgoing_wanted_ = 0;         // all of it
    Picoseconds outgoing_writing_ = 0;        // what the card then needs
    Scheduler* scheduler_ = nullptr;
    std::function<Picoseconds()> now_;
    std::function<void()> alarm_set_;
    std::uint64_t event_ = 0;  // not 0: data are on their way
    bool to_card_ = false;     // that way
    bool timed_commands_ = false;
    std::uint64_t command_ = 0;  // not 0: a command or its answer is on its way
    bool level_ = false;
    std::uint64_t commands_ = 0;
};

}  // namespace vitaemu
