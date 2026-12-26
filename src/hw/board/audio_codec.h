// The audio codec, a Wolfson WM1803 at 0x1A on I2C bus 0: 16-bit registers behind 16-bit
// addresses, high bytes first, that keep what they are given. What it plays goes through its volumes and
// switches, and what it records too. The program in its own sound processor is not modelled.
// docs/hardware/audio.md.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <vector>

#include "hw/board/controls.h"
#include "hw/soc/i2c.h"
#include "hw/soc/sound_line.h"

namespace vitaemu {

class AudioCodec : public I2cDevice {
public:
    static constexpr unsigned kAddress = 0x1A;
    static constexpr std::size_t kRegisters = 0x8000;  // addresses wrap: STANDINS.md, 263

    AudioCodec();
    void start(bool read) override;
    void write(std::uint8_t byte) override;
    std::uint8_t read() override;

    std::function<void()> before_change;  // what has been played until now is still as it was
    // What comes out for these: of the speakers if they are on, else of the headphones.
    std::vector<SoundFrame> play(const std::vector<SoundFrame>& frames) const;
    // What it sends for what the console's own microphone hears, and that of a headset in the socket.
    std::vector<SoundFrame> record(const std::vector<std::int16_t>& heard) const;
    void plug(Jack jack);  // into the headphones' socket

private:
    void next();
    void set(std::uint16_t value);
    std::uint16_t value() const;  // of the register at_, as it reads
    void defaults();
    std::int32_t gain(unsigned side) const;

    std::array<std::uint16_t, kRegisters> registers_{};
    std::array<std::uint16_t, 10> volumes_{};  // as they are in use: a write says when both sides change
    std::uint16_t right_amplifier_ = 0;        // the one register that reads as something else
    std::uint16_t at_ = 0;
    unsigned written_ = 0;  // bytes since the address
    bool low_ = false;      // the next byte is a register's low one
    std::uint8_t high_ = 0;
    Jack jack_ = Jack::empty;
};

}  // namespace vitaemu
