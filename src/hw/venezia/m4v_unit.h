// The MPEG-4 Part 2 mode of Venezia's macroblock unit (and the short video header's): the
// macroblocks of a video packet, parsed into the five row tables the firmware decodes from.
// The tables' form is that of the firmware's own parser, which it runs for data partitioning.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <vector>

#include "hw/venezia/stream_bits.h"

namespace vitaemu {

class M4vUnit {
public:
    // Records, vectors and the Y, Cb and Cr coefficients.
    static constexpr unsigned kTables = 5;
    // A table's bytes for a row of the run, from 0.
    using Rows = std::function<std::span<std::uint8_t>(unsigned table, unsigned row)>;

    struct Result {
        std::uint32_t status, left, bits;
    };

    void load(std::span<const std::uint8_t> stream);
    void pass(std::size_t count) { bits_.pass(count); }
    // Registers 0xC0..0xC3, by word; false for a value not known.
    bool write(unsigned index, std::uint32_t value);
    // `row_left` is register 0x40, the macroblocks up to the end of the run's first row.
    // False where it does not fit the packet the unit was told of.
    bool run(std::uint32_t count, std::uint32_t row_left, const Rows& rows, Result& result);

private:
    static constexpr std::int16_t kNoDc = 1024;
    // The scaled DCs a neighbour predicts from: blocks 2, 3 (or 1, 3 on the left), Cb and Cr.
    using Edge = std::array<std::int16_t, 4>;
    static constexpr Edge kNoEdge = {kNoDc, kNoDc, kNoDc, kNoDc};
    struct Cursor {  // into a row, which run() has seen is long enough
        std::uint8_t* at = nullptr;
        void put(std::int16_t value);
    };

    void packet(std::uint32_t where);
    void macroblock(std::array<Cursor, kTables>& out);
    bool packet_ends() const;
    bool coefficients(std::array<std::int32_t, 64>& block, bool intra, unsigned first);
    std::int32_t dc_differential(bool luma);
    std::int16_t motion_component();

    StreamBits bits_;
    // Registers 0xC0 and 0xC1.
    bool short_header_ = false;
    unsigned picture_quant_ = 0, coding_ = 0, threshold_ = 0, fcode_ = 0;
    // The packet: where it is and what its macroblocks take from the ones before.
    unsigned width_ = 0, column_ = 0, quant_ = 0;
    std::vector<Edge> above_;
    Edge left_ = kNoEdge, corner_ = kNoEdge;
};

}  // namespace vitaemu
