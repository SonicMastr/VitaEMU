#include "hw/board/audio_codec.h"

#include <algorithm>
#include <cmath>

namespace vitaemu {

namespace {
constexpr unsigned kIdentity = 1, kBusy = 0x5D;
constexpr std::uint16_t kRevision1 = 0x1000;

// The registers of the WM8962 family, whose documents are public. Volumes: left, then right.
// Headphones, converter, speakers; of recording the amplifiers and the converters.
constexpr unsigned kVolume[5] = {0x02, 0x0A, 0x28, 0x00, 0x15};
constexpr std::uint16_t kVolumeBits[5] = {0x7F, 0xFF, 0x7F, 0x3F, 0xFF};
constexpr std::uint16_t kUpdate = 0x100;             // of a volume: both sides change now
constexpr unsigned kConverter = 0x05, kPower = 0x1A, kSpeakers = 0x31, kHeadphones = 0x45;
constexpr std::uint16_t kMute = 0x08;                // of the converter
constexpr int kConverterEven = 0xC0, kEven = 0x79;   // the codes for 0 dB: steps of 3/8 dB, 0 mutes; steps of 1 dB
constexpr int kLowest = 0x30;                        // -73 dB; below it an output is mute
constexpr std::int64_t kUnity = 1 << 24;             // of a gain

// Recording
constexpr unsigned kReset = 0x0F, kInputPower = 0x19, kMixers = 0x1F, kMixerVolume = 0x20, kMixerInputs = 0x22, kAmplifier = 0x25;
constexpr unsigned kInterface = 0x07, kSequencer = 0x5A;
constexpr std::uint16_t kStart = 0x80, kInputUp = 0x12, kChipDown = 0x1B;  // of the sequencer: go, and where
constexpr std::uint16_t kInputMute = 0x80;
constexpr std::uint16_t kMicrophoneSupply = 0x02;  // of kInputPower: for a headset's
// Whether that supply's current is more than a microphone takes: a plug with three contacts ties it to ground.
constexpr unsigned kSupplyWatch = 0x30;
constexpr std::uint16_t kWatches = 0x200, kGrounded = 0x80;
constexpr int kMixerDecibels[] = {0, 6, 13, 18, 20, 24, 27, 30};
// How far the microphone's strongest sound is below the converter's: what the driver makes up
// for with its settings for the console's own microphone (docs/STANDINS.md).
constexpr int kMicrophone = -26;

std::int16_t louder(std::int16_t sample, std::int64_t gain) {
    return static_cast<std::int16_t>(std::clamp<std::int64_t>((gain * sample + kUnity / 2) >> 24, -32768, 32767));
}
}  // namespace

AudioCodec::AudioCodec() { defaults(); }

void AudioCodec::defaults() {
    registers_.fill(0);
    volumes_.fill(0);
    registers_[kIdentity] = kRevision1;
    for (unsigned side = 0; side < 2; side++) {
        volumes_[2 + side] = registers_[kVolume[1] + side] = kConverterEven;
        volumes_[8 + side] = registers_[kVolume[4] + side] = kConverterEven;
        registers_[kMixerVolume + side] = 0x145;
        registers_[kAmplifier + side] = 0x08;
    }
    registers_[kMixerInputs] = 0x09;
    registers_[kVolume[3]] = right_amplifier_ = 0x9F;
    volumes_[6] = volumes_[7] = 0x1F;
}

void AudioCodec::plug(Jack jack) {
    if (jack != jack_ && before_change)
        before_change();
    jack_ = jack;
}

void AudioCodec::start(bool read) {
    if (!read)
        written_ = 0;
    low_ = false;
}

void AudioCodec::next() {
    at_ = static_cast<std::uint16_t>((at_ + 1) % kRegisters);
    low_ = false;
}

void AudioCodec::write(std::uint8_t byte) {
    if (written_ < 2) {
        at_ = static_cast<std::uint16_t>(written_++ == 0 ? byte << 8 : ((at_ & 0xFF00) | byte) % kRegisters);
        return;
    }
    if (!low_) {
        high_ = byte;
        low_ = true;
        return;
    }
    set(static_cast<std::uint16_t>(high_ << 8 | byte));
    next();
}

void AudioCodec::set(std::uint16_t value) {
    if (before_change)
        before_change();
    if (at_ == kReset)
        return defaults();
    // What it says of itself stays: its revision, and that it is done with everything.
    if (at_ != kIdentity && at_ != kBusy)
        registers_[at_] = value;
    if (at_ == kIdentity)  // written, it is the volume of the right amplifier
        right_amplifier_ = value;
    for (std::size_t n = 0; n < std::size(kVolume); n++)
        if (at_ - kVolume[n] < 2 && (value & kUpdate))
            for (unsigned side = 0; side < 2; side++) {
                const unsigned at = kVolume[n] + side;
                volumes_[2 * n + side] = (at == kIdentity ? right_amplifier_ : registers_[at]) & kVolumeBits[n];
            }
    // The sequencer's own lists of writes, of which the driver starts these two by their place.
    // Only what they do to recording is done.
    if (at_ == kSequencer && value == (kStart | kInputUp))
        registers_[kMixers] = 0x03;
    if (at_ == kSequencer && value == (kStart | kChipDown))
        registers_[kInputPower] = registers_[kMixers] = 0;
}

std::int32_t AudioCodec::gain(unsigned side) const {
    const auto on = [&](unsigned at, unsigned left_bit) { return (registers_[at] >> (left_bit - side) & 1) != 0; };
    const bool speakers = (registers_[kSpeakers] & 0xC0) != 0;
    // Of the left side the higher bit, but for the speakers' amplifier.
    const bool open = speakers ? on(kPower, 4) && (registers_[kSpeakers] >> (6 + side) & 1)
                               : on(kPower, 6) && !on(kPower, 1) && (registers_[kHeadphones] >> (side ? 0 : 4) & 0xF) == 0xF;
    const int converter = volumes_[2 + side], output = volumes_[(speakers ? 4 : 0) + side];
    if (!open || !on(kPower, 8) || (registers_[kConverter] & kMute) || !converter || output < kLowest)
        return 0;
    const int eighths = 8 * (output - kEven) + 3 * (converter - kConverterEven);
    return static_cast<std::int32_t>(std::lround(std::pow(10.0, eighths / 160.0) * kUnity));
}

std::vector<SoundFrame> AudioCodec::play(const std::vector<SoundFrame>& frames) const {
    const std::int64_t gains[2] = {gain(0), gain(1)};
    std::vector<SoundFrame> out(frames);
    for (SoundFrame& frame : out)
        for (unsigned side = 0; side < 2; side++)
            frame[side] = louder(frame[side], gains[side]);
    return out;
}

std::vector<SoundFrame> AudioCodec::record(const std::vector<std::int16_t>& heard) const {
    std::vector<SoundFrame> out(heard.size());
    // Of the four inputs of the left amplifier the first is the console's microphone, of the right one's a
    // headset's, which needs its supply. The others lead to plugs with nothing in them.
    for (unsigned side = 0; side < 2; side++) {
        // Of two bits side by side the left half has the higher one.
        const auto both = [&](unsigned at, std::uint16_t left) { return (registers_[at] & (left >> side)) == left >> side; };
        const std::uint16_t amplifier = side ? right_amplifier_ : registers_[kVolume[3]];
        const bool on = both(kInputPower, 0x28) && (registers_[kAmplifier + side] & 0x18) == 0x18 && (registers_[kMixerInputs] & (side ? 0x01 : 0x08)) &&
                        both(kMixers, 0x02) && !both(kMixers, 0x08) && !(amplifier & kInputMute) && volumes_[8 + side] &&
                        (side == 0 || (jack_ == Jack::headset && (registers_[kInputPower] & kMicrophoneSupply)));
        if (!on)
            continue;
        // In eighths of a decibel: the amplifier has steps of 3/4, the mixer its list, the converter 3/8.
        const int eighths = 6 * (volumes_[6 + side] - 0x1F) + 8 * kMixerDecibels[registers_[kMixerVolume + side] >> 3 & 7] +
                            3 * (volumes_[8 + side] - kConverterEven) + 8 * kMicrophone;
        const std::int64_t gain = std::llround(std::pow(10.0, eighths / 160.0) * kUnity) * (registers_[kConverter] & (0x20 << side) ? -1 : 1);
        const unsigned to = registers_[kInterface] & 0x100 ? 1 - side : side;  // the two swapped
        for (std::size_t i = 0; i < heard.size(); i++)
            out[i][to] = louder(heard[i], gain);
    }
    return out;
}

std::uint16_t AudioCodec::value() const {
    if (at_ != kSupplyWatch)
        return registers_[at_];
    const bool grounded = jack_ == Jack::headphones && (registers_[kInputPower] & kMicrophoneSupply) && (registers_[at_] & kWatches);
    return static_cast<std::uint16_t>((registers_[at_] & ~kGrounded) | (grounded ? kGrounded : 0));
}

std::uint8_t AudioCodec::read() {
    if (!low_) {
        low_ = true;
        return static_cast<std::uint8_t>(value() >> 8);
    }
    const auto byte = static_cast<std::uint8_t>(value());
    next();
    return byte;
}

}  // namespace vitaemu
