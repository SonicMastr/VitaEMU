// The controller of the memory card slot (MSIF): one packet at a time through a FIFO, or a small
// program of the driver's that runs a whole command with DMA; status bits and an interrupt.
// docs/hardware/msif.md.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <span>
#include <string>

#include "core/bus.h"
#include "core/device.h"
#include "core/diagnostics.h"
#include "core/scheduler.h"
#include "hw/board/memory_stick.h"
#include "hw/soc/msif_lines.h"

namespace vitaemu {

class Msif : public Device {  // 0xE0900000, size 0x1000
public:
    // `now` is where the machine is inside its slice, which `scheduler` learns at the end;
    // `alarm_set`: an event was scheduled.
    Msif(Bus& bus, Diagnostics& diag, Scheduler& scheduler, std::function<Picoseconds()> now, std::function<void()> alarm_set);
    std::function<void(bool level)> on_interrupt;
    std::function<unsigned()> card_clock;  // in Hz; 0: it stands still
    // What pervasive's clock register for this block selects, in Hz.
    static unsigned clock_of(std::uint32_t select);

    void plug(MemoryStick* stick);         // null: the slot is empty. The stick outlives its stay.
    // An SD card on a passive adapter instead of a stick; null: none. What passes goes over the lines.
    void plug_adapter(SlotAdapter* adapter);
    void set_power(bool on);               // the slot's supply, which the stick gets

    const char* name() const override { return "msif"; }
    std::uint32_t read(Addr offset, unsigned size) override;
    void write(Addr offset, unsigned size, std::uint32_t value) override;
    void reset() override;

private:
    struct Packet {
        unsigned kind = 0, size = 0;
        bool active = false, to_stick = false, arrived = false, sound = true;
        std::size_t moved = 0;  // bytes through the FIFO
        std::array<std::uint8_t, 0x800> data{};
    };
    struct Channel {
        std::uint32_t address = 0, next = 0, control = 0, unknown = 0;
        std::uint32_t left = 0;  // bytes of this piece
        void begin(std::uint32_t value);
    };

    std::uint16_t half(Addr offset) const;
    std::uint32_t status();
    std::uint32_t fifo_read();
    void fifo_write(std::uint32_t value);
    void line();
    unsigned width() const;
    std::uint8_t calls() const;            // what the lines say between packets, as an interrupt register
    Picoseconds on_the_bus(std::size_t size) const;
    void after(std::uint64_t& event, Picoseconds time, std::function<void()> then);
    void drop(std::uint64_t& event);
    bool fifo_ready() const;

    void start_packet(std::uint32_t word, bool by_program);
    void send();
    bool exchange();              // with the stick
    PacketResult pass_lines();    // with whatever is on the adapter
    Picoseconds period() const;   // of the card's clock
    void packet_over(bool answered);
    void stick_works();

    void reset_program();
    void reset_host();
    void run_program();
    bool instruction();           // false: it waits, or is over
    void run_packet(unsigned words, std::function<void()> then);
    void end_program(std::uint16_t result);
    // DMA channel 1's memory for that many bytes, piece by piece: where, how far it is, how much.
    bool by_dma(std::size_t size, const std::function<bool(Addr, std::size_t, std::size_t)>& piece);
    bool to_memory(ByteSpan data);
    bool from_memory(std::span<std::uint8_t> data);
    void bad(const std::string& what);

    Bus& bus_;
    Diagnostics& diag_;
    Scheduler& scheduler_;
    std::function<Picoseconds()> now_;
    std::function<void()> alarm_set_;
    MemoryStick* stick_ = nullptr;
    SlotAdapter* adapter_ = nullptr;
    bool power_ = false, level_ = false;

    // The host part
    std::uint16_t events_ = 0, control_ = 0, command_ = 0;
    Packet packet_;
    std::array<Channel, 2> dma_{};
    std::uint32_t interface_ = 0;

    // The part that runs programs
    std::array<std::uint16_t, 256> program_{};
    std::array<std::uint8_t, 7> long_command_{};
    unsigned long_command_size_ = 0;
    std::uint16_t address_ = 0, mode_ = 0, result_ = 0, count_ = 0, reset_ = 0, media_ = 0, code_ = 0;
    std::uint16_t latch_ = 0, answer_ = 0, lines_ = 0;  // internal registers 0, 0xB4 and 0xB8
    std::uint32_t configuration_ = 0;
    bool running_ = false, done_ = false, equal_ = false, stick_called_ = false, waits_ = false;

    std::uint64_t packet_event_ = 0, program_event_ = 0, stick_event_ = 0;  // 0: none
};

}  // namespace vitaemu
