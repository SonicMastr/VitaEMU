// An SD card at its contacts: what it samples and drives with each clock, in SD mode with one data
// line. High capacity, sectors from a file. docs/hardware/sd-adapter.md.
#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

#include "core/diagnostics.h"
#include "core/scheduler.h"
#include "storage/block_device.h"

namespace vitaemu {

// What somebody does with a bundle of lines: a bit per line.
struct Pins {
    std::uint8_t driven = 0, high = 0;
};

class SdCard {
public:
    static constexpr unsigned kDat0 = 0, kDat1 = 1, kDat2 = 2, kDat3 = 3, kCmd = 4, kPins = 5;  // the bits
    // From a read command to its data, from one sector to the next, to write one, to begin.
    static constexpr Picoseconds kAccess = 200'000'000, kGap = 3'000'000, kProgram = 250'000'000, kStart = 50'000'000'000;
    static constexpr std::uint16_t kAddress = 0x1234;  // the first it gives itself (RCA)

    // FormatError for a size that such a card cannot state: whole 512 KB, 2 TB at most.
    SdCard(std::shared_ptr<BlockDevice> storage, Diagnostics& diag);

    void set_power(bool on);
    Pins pins() const { return out_; }
    // The clock's rising edge, with these levels on its lines, and then the falling one.
    void clock(std::uint8_t levels, Picoseconds now);

    unsigned answers_after = 8;  // clocks; cards may take 2 to 64
    struct Heard {
        std::uint64_t clocks = 0, commands = 0, spoilt = 0, answers = 0, sectors_read = 0, sectors_written = 0;
    };
    const Heard& heard() const { return heard_; }  // since it was made

    static std::uint8_t crc7(const std::vector<std::uint8_t>& bits);    // of a command or an answer
    static std::uint16_t crc16(const std::vector<std::uint8_t>& bits);  // of a sector on one line

private:
    using Bits = std::vector<std::uint8_t>;
    enum class State : unsigned { Idle, Ready, Identification, Standby, Transfer, Sending, Receiving, Programming };

    void frame(std::uint64_t bits, unsigned dat3, Picoseconds now);
    void command(unsigned index, std::uint32_t argument, unsigned dat3, Picoseconds now);
    void answer(unsigned index, std::uint32_t word, bool checked = true);
    void answer_status(unsigned index);
    void answer_wide(const std::array<std::uint8_t, 16>& reg);
    void illegal() { errors_ |= 0x0040'0000; }
    void data(const Bytes& bytes);  // to send, as one block
    void receive(bool level, Picoseconds now);
    void work_on(Picoseconds now);  // what ends by itself
    void drive_command();
    void drive_data(Picoseconds now);
    void not_modelled(const char* what);

    std::shared_ptr<BlockDevice> storage_;
    Diagnostics& diag_;
    std::array<std::uint8_t, 16> cid_{}, csd_{};
    Heard heard_;
    Pins out_;
    bool power_ = false;
    std::uint64_t clocks_ = 0;  // since the supply came

    State state_ = State::Idle;
    std::uint16_t rca_ = 0;
    // Of the status word: about the command before, for the next one only; and until an answer has it.
    std::uint32_t errors_ = 0, shown_ = 0, lasting_ = 0;
    bool application_ = false, second_version_ = false;
    Picoseconds ready_at_ = 0;

    std::uint64_t in_ = 0;  // a command as it comes in, and how many of its bits
    unsigned in_count_ = 0;
    Bits answer_;
    std::size_t answer_at_ = 0;
    unsigned answer_wait_ = 0;

    Bits send_;             // a block, or what the card says of one that came
    std::size_t send_at_ = 0;
    unsigned send_wait_ = 0;
    Picoseconds send_from_ = 0, busy_until_ = 0;
    bool more_ = false, busy_ = false, armed_ = false;
    std::uint64_t sector_ = 0;
    Bits block_;            // one that comes in
};

}  // namespace vitaemu
