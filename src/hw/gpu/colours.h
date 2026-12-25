// The colours of a surface whose pixels are not the bits of the output registers: channels of
// fewer bits, small floats, one exponent for three. docs/hardware/gpu.md.
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>

namespace vitaemu {

// What an output register holds, as far as the mean of samples hangs on it.
enum class Channels : std::uint8_t { Bytes, SignedBytes, Shorts, SignedShorts, Halves, Floats };

// One output register of a pixel, from the two or four samples of it. Whole numbers are cut off
// downwards. 16-bit floats are added one by one, or in pairs where the pixel has one register;
// what is too small for a leading one counts as 0. Not for 32-bit floats, which have no mean.
std::uint32_t mean_of_samples(Channels channels, bool one_register, std::span<const std::uint32_t> samples);

class ColourPacking {
public:
    // Of the surface's first word: the format and the swizzle that a packing hangs on.
    static constexpr std::uint32_t kFormat = 0xF380'0000, kSwizzle = 0x0030'0000;
    enum class Gamma : std::uint8_t { None, First, Both };  // of one or two channels; where there are three, all of those have it

    // Nothing for a format that needs none. Throws GpuUnknown.
    static std::optional<ColourPacking> of(std::uint32_t word, Gamma gamma, bool dither);

    unsigned bytes() const { return bytes_; }      // of a pixel in memory
    unsigned registers() const { return halves_ == 4 ? 2 : 1; }
    Channels channels() const { return halves_ ? Channels::Halves : Channels::Bytes; }

    // The pixel at (x, y) as memory has it, from its output registers.
    std::uint32_t pack(std::uint32_t low, std::uint32_t high, unsigned x, unsigned y) const;

private:
    enum class Way : std::uint8_t { Fixed, Floats, Shared };  // what red, green and blue become

    std::uint32_t fixed(unsigned channel, std::uint32_t raw, unsigned x, unsigned y) const;

    Way way_ = Way::Fixed;
    unsigned bytes_ = 4, halves_ = 0;           // how many 16-bit floats the registers hold; 0: four bytes
    unsigned curved_ = 0;                       // the first so many channels get gamma
    bool dither_ = false;
    std::array<std::uint8_t, 4> bits_{};        // of red, green, blue and alpha; 0: not there
    std::array<std::uint8_t, 4> order_{};       // which comes first in memory, from the low end
};

}  // namespace vitaemu
