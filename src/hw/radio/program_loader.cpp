#include "hw/radio/program_loader.h"

#include <array>
#include <string>

#include "common/numbers.h"

namespace vitaemu {

namespace {
constexpr std::uint32_t kPolynomial = 0x04C1'1DB7;
constexpr std::uint32_t kData = 1, kEnd = 4;  // kinds of blocks
constexpr std::uint32_t kSum = 4, kLargest = 2048;

constexpr auto kTable = [] {
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t n = 0; n < table.size(); n++) {
        std::uint32_t value = n << 24;
        for (unsigned bit = 0; bit < 8; bit++)
            value = value << 1 ^ (value >> 31 ? kPolynomial : 0);
        table[n] = value;
    }
    return table;
}();

// The last four bytes, the highest first, are the checksum of those before.
bool is_right(ByteSpan data) {
    const ByteSpan sum = data.last(kSum);
    return loader_checksum(data.first(data.size() - kSum)) ==
           (std::uint32_t{sum[0]} << 24 | sum[1] << 16 | sum[2] << 8 | sum[3]);
}
}  // namespace

std::uint32_t loader_checksum(ByteSpan data) {
    std::uint32_t sum = 0;
    for (const std::uint8_t byte : data)
        sum = sum << 8 ^ kTable[sum >> 24 ^ byte];
    return sum;
}

void ProgramLoader::reset() {
    address_ = body_ = 0;
    again_ = complete_ = false;
}

void ProgramLoader::take(ByteSpan data) {
    const std::uint32_t size = body_ ? body_ : kHeader;
    if (complete_ || data.size() < size)
        return;
    data = data.first(size);
    again_ = !is_right(data);
    if (again_)
        return;
    if (body_) {
        body_ = 0;
        if (!bus_.write_block(address_, data.first(size - kSum)))
            diag_.stop("radio chip", "a part of its program for " + hex_number(address_) + ", no memory");
        return;
    }
    const std::uint32_t kind = rd32(data, 0);
    address_ = rd32(data, 4);
    body_ = rd32(data, 8);
    complete_ = kind == kEnd;
    if ((kind != kData && kind != kEnd) || body_ > kLargest || (kind == kData && body_ <= kSum)) {
        diag_.stop("radio chip", "a part of its program of kind " + std::to_string(kind) + " with " +
                                     std::to_string(body_) + " bytes");
    }
}

}  // namespace vitaemu
