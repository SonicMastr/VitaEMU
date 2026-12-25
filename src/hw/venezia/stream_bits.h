// The bits of a video stream as Venezia's macroblock unit reads them.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace vitaemu {

// Thrown where the stream is not one: the unit reports that, and the firmware goes on.
struct BrokenStream {};

class StreamBits {
public:
    StreamBits() = default;
    // `escaped`: 00 00 03 stands for 00 00, as in an H.264 NAL unit, which also ends with a
    // one and zeros that are not data.
    StreamBits(std::span<const std::uint8_t> bytes, bool escaped) {
        unsigned zeros = 0;
        for (std::uint8_t b : bytes) {
            if (escaped && zeros >= 2 && b == 3) {
                zeros = 0;
                continue;
            }
            zeros = b ? 0 : zeros + 1;
            bytes_.push_back(b);
        }
        end_ = bytes_.size() * 8;
        bytes_.resize(bytes_.size() + kPast);
        if (escaped) {
            while (end_ > 0 && !bit(end_ - 1))
                end_--;
            end_ -= end_ > 0;
        }
    }

    std::size_t position() const { return at_; }
    bool more() const { return at_ < end_; }
    std::uint32_t peek(unsigned count) const {  // zeros after the end
        std::uint64_t value = 0;
        for (unsigned i = 0; i < 5 && !bytes_.empty(); i++)
            value = value << 8 | bytes_[at_ / 8 + i];
        return static_cast<std::uint32_t>(value >> (40 - at_ % 8 - count) & ((std::uint64_t{1} << count) - 1));
    }
    void skip(std::size_t count) {
        if (at_ + count > end_)
            throw BrokenStream{};
        at_ += count;
    }
    // To the data of a slice or a packet; there may be less than that.
    void pass(std::size_t count) { at_ = std::min(at_ + count, end_); }
    std::uint32_t read(unsigned count) {
        const std::uint32_t value = peek(count);
        skip(count);
        return value;
    }
    void align() { skip((8 - at_ % 8) % 8); }
    unsigned zeros(unsigned most) {  // zeros up to a one, and that one
        unsigned n = 0;
        while (!read(1))
            if (++n > most)
                throw BrokenStream{};
        return n;
    }
    std::uint32_t ue() {
        const unsigned n = zeros(31);
        return (std::uint32_t{1} << n) - 1 + read(n);
    }
    std::int32_t se() {
        const std::uint32_t code = ue();
        const std::int32_t half = static_cast<std::int32_t>(code / 2);
        return code & 1 ? half + 1 : -half;
    }

private:
    static constexpr std::size_t kPast = 8;  // zeros a peek near the end sees
    bool bit(std::size_t at) const { return bytes_[at / 8] >> (7 - at % 8) & 1; }

    std::vector<std::uint8_t> bytes_;
    std::size_t at_ = 0, end_ = 0;
};

}  // namespace vitaemu
