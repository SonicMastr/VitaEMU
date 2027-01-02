// What takes frames from the air and sends them (0x8000A000). The program leaves those that shall go in rings in the
// packet memory and finds those that came in others; events tell it of both. It has a table of addresses and a clock.
// What of it is not modelled: docs/STANDINS.md, 436.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <utility>

#include "core/bus.h"
#include "hw/radio/air_frame.h"
#include "hw/radio/radio_wires.h"
#include "hw/register_list.h"

namespace vitaemu {

class RadioMac final : public RegisterList {
public:
    static constexpr Addr kSize = 0x1000;

    // What it has on its other side
    struct Air {
        std::function<unsigned()> tuned;                  // the radio, to how many MHz
        std::function<bool(const AirFrame& frame)> send;  // whether somebody says that it has arrived
    };

    RadioMac(RadioWires& wires, Bus& memories, Air air);
    std::uint32_t read(Addr offset, unsigned size) override;
    void write(Addr offset, unsigned size, std::uint32_t value) override;
    void reset() override;

    // A frame has come to its end in the air. Whether this says that it has arrived.
    bool hear(const AirFrame& frame);

private:
    struct Entry {
        std::uint32_t low = 0, high = 0;
    };
    static constexpr unsigned kEntries = 256;

    struct ReceiveRing;
    struct TransmitRing;
    struct Sending {
        const TransmitRing* ring = nullptr;
        Addr request = 0;
        AirFrame frame;
        unsigned tries = 0;
        std::uint64_t event = 0;  // its end
    };

    std::uint32_t word(Addr offset);
    void use_table(std::uint32_t command);
    std::uint64_t clock() const;  // in microseconds, for everybody in a network the same
    void set_clock(std::uint64_t to) { ahead_ += to - clock(); }
    bool stands() const;
    void raise(std::uint32_t events);
    void tell();

    static const ReceiveRing& ring_for(const AirFrame& frame);
    bool is_for_this(const AirFrame& frame) const;
    bool put(const ReceiveRing& ring, ByteSpan record);

    const TransmitRing* next_ring() const;  // nullptr: nothing waits, or nothing that may go
    void send_next();
    void try_sending(Sending& now);
    void tried(Sending& now);
    void finish(const Sending& now, bool arrived);
    std::optional<AirFrame> frame_of(Addr request);  // none: the run is stopped
    std::optional<unsigned> rate_of(Addr request);

    std::uint32_t memory(Addr at);
    void set_memory(Addr at, std::uint32_t value);
    void cannot(const std::string& what) { wires_.diag.stop("radio chip MAC", what + " is not modelled"); }

    RadioWires& wires_;
    Bus& bus_;
    Air air_;
    std::array<Entry, kEntries> table_{};
    std::uint64_t ahead_ = 0;              // of our own time
    std::uint32_t events_ = 0, told_ = 0;  // told: those that the program has read
    std::optional<Sending> sending_;
};

}  // namespace vitaemu
