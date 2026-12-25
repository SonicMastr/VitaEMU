// Syntax and VLC tables: ISO/IEC 14496-2 (tables B-6 to B-8, B-12 to B-17) and ITU-T H.263.
#include "hw/venezia/m4v_unit.h"

#include <algorithm>
#include <cstdlib>

namespace vitaemu {
namespace {
constexpr std::uint32_t kGoesOn = 0, kEndedWithin = 1, kEndedAtLast = 3, kBroken = 129;
constexpr unsigned kInter = 0, kInterQ = 1, kInter4v = 2, kIntra = 3, kIntraQ = 4, kNotCoded = 9, kStuffing = 255;

struct Code {
    std::uint16_t code;
    std::uint8_t length;
};

// A VLC by the next `Bits` bits: the index of the code they begin with, or -1.
template <unsigned Bits>
struct Vlc {
    std::array<std::int16_t, 1u << Bits> index;
    std::array<std::uint8_t, 1u << Bits> length;
    template <std::size_t N>
    constexpr explicit Vlc(const Code (&codes)[N]) : index{}, length{} {
        index.fill(-1);
        for (std::size_t i = 0; i < N; i++) {
            const unsigned spare = Bits - codes[i].length;
            for (unsigned k = 0; k < 1u << spare; k++) {
                index[(codes[i].code << spare) + k] = static_cast<std::int16_t>(i);
                length[(codes[i].code << spare) + k] = codes[i].length;
            }
        }
    }
    int read(StreamBits& bits) const {
        const std::uint32_t next = bits.peek(Bits);
        if (index[next] < 0)
            throw BrokenStream{};
        bits.skip(length[next]);
        return index[next];
    }
};

// TCOEF: the codes, shared by both tables, in the order (last, run, level); then ESCAPE.
constexpr Code kInterCodes[] = {
    {0x2,2},{0xf,4},{0x15,6},{0x17,7},{0x1f,8},{0x25,9},{0x24,9},{0x21,10},{0x20,10},{0x7,11},{0x6,11},{0x20,11},
    {0x6,3},{0x14,6},{0x1e,8},{0xf,10},{0x21,11},{0x50,12},{0xe,4},{0x1d,8},{0xe,10},{0x51,12},{0xd,5},{0x23,9},
    {0xd,10},{0xc,5},{0x22,9},{0x52,12},{0xb,5},{0xc,10},{0x53,12},{0x13,6},{0xb,10},{0x54,12},{0x12,6},{0xa,10},
    {0x11,6},{0x9,10},{0x10,6},{0x8,10},{0x16,7},{0x55,12},{0x15,7},{0x14,7},{0x1c,8},{0x1b,8},{0x21,9},{0x20,9},
    {0x1f,9},{0x1e,9},{0x1d,9},{0x1c,9},{0x1b,9},{0x1a,9},{0x22,11},{0x23,11},{0x56,12},{0x57,12},
    {0x7,4},{0x19,9},{0x5,11},{0xf,6},{0x4,11},{0xe,6},{0xd,6},{0xc,6},{0x13,7},{0x12,7},{0x11,7},{0x10,7},{0x1a,8},
    {0x19,8},{0x18,8},{0x17,8},{0x16,8},{0x15,8},{0x14,8},{0x13,8},{0x18,9},{0x17,9},{0x16,9},{0x15,9},{0x14,9},
    {0x13,9},{0x12,9},{0x11,9},{0x7,10},{0x6,10},{0x5,10},{0x4,10},{0x24,11},{0x25,11},{0x26,11},{0x27,11},{0x58,12},
    {0x59,12},{0x5a,12},{0x5b,12},{0x5c,12},{0x5d,12},{0x5e,12},{0x5f,12},{0x3,7}};
constexpr Code kIntraCodes[] = {
    {0x2,2},{0x6,3},{0xf,4},{0xd,5},{0xc,5},{0x15,6},{0x13,6},{0x12,6},{0x17,7},{0x1f,8},{0x1e,8},{0x1d,8},{0x25,9},
    {0x24,9},{0x23,9},{0x21,9},{0x21,10},{0x20,10},{0xf,10},{0xe,10},{0x7,11},{0x6,11},{0x20,11},{0x21,11},{0x50,12},
    {0x51,12},{0x52,12},{0xe,4},{0x14,6},{0x16,7},{0x1c,8},{0x20,9},{0x1f,9},{0xd,10},{0x22,11},{0x53,12},{0x55,12},
    {0xb,5},{0x15,7},{0x1e,9},{0xc,10},{0x56,12},{0x11,6},{0x1b,8},{0x1d,9},{0xb,10},{0x10,6},{0x22,9},{0xa,10},
    {0xd,6},{0x1c,9},{0x8,10},{0x12,7},{0x1b,9},{0x54,12},{0x14,7},{0x1a,9},{0x57,12},{0x19,8},{0x9,10},{0x18,8},
    {0x23,11},{0x17,8},{0x19,9},{0x18,9},{0x7,10},{0x58,12},
    {0x7,4},{0xc,6},{0x16,8},{0x17,9},{0x6,10},{0x5,11},{0x4,11},{0x59,12},{0xf,6},{0x16,9},{0x5,10},{0xe,6},{0x4,10},
    {0x11,7},{0x24,11},{0x10,7},{0x25,11},{0x13,7},{0x5a,12},{0x15,8},{0x5b,12},{0x14,8},{0x13,8},{0x1a,8},{0x15,9},
    {0x14,9},{0x13,9},{0x12,9},{0x11,9},{0x26,11},{0x27,11},{0x5c,12},{0x5d,12},{0x5e,12},{0x5f,12},{0x3,7}};
constexpr unsigned kEscape = 102;
static_assert(std::size(kInterCodes) == kEscape + 1 && std::size(kIntraCodes) == kEscape + 1);

// The largest level of each run, without and with `last`: it gives the symbols' order.
struct Levels {
    std::array<std::uint8_t, 41> most[2];
};
constexpr Levels levels(std::initializer_list<int> a, int a_ones, std::initializer_list<int> b, int b_ones) {
    Levels l{};
    const std::initializer_list<int> given[2] = {a, b};
    const int ones[2] = {a_ones, b_ones};
    for (unsigned last = 0; last < 2; last++) {
        unsigned run = 0;
        for (int v : given[last])
            l.most[last][run++] = static_cast<std::uint8_t>(v);
        for (int i = 0; i < ones[last]; i++)
            l.most[last][run++] = 1;
    }
    return l;
}
constexpr Levels kLevels[2] = {levels({12, 6, 4, 3, 3, 3, 3, 2, 2, 2, 2}, 16, {3, 2}, 39),
                               levels({27, 10, 5, 4, 3, 3, 3, 3, 2, 2}, 5, {8, 3, 2, 2, 2, 2, 2}, 14)};

struct Coefficient {
    std::uint8_t last, run, level;
};
struct Tcoef {
    std::array<Coefficient, kEscape> symbol{};
    // RMAX: the longest run a level has, by `last` and level.
    std::array<std::uint8_t, 28> longest[2]{};
    constexpr explicit Tcoef(const Levels& l) {
        unsigned n = 0;
        for (unsigned last = 0; last < 2; last++)
            for (unsigned run = 0; run < l.most[last].size(); run++)
                for (unsigned level = 1; level <= l.most[last][run]; level++) {
                    symbol[n++] = {std::uint8_t(last), std::uint8_t(run), std::uint8_t(level)};
                    longest[last][level] = std::uint8_t(run);
                }
    }
};
constexpr Tcoef kTcoef[2] = {Tcoef(kLevels[0]), Tcoef(kLevels[1])};  // inter, intra
const Vlc<12> kTcoefVlc[2] = {Vlc<12>(kInterCodes), Vlc<12>(kIntraCodes)};

// MCBPC of I and P VOPs: mb_type << 2 | cbpc, and stuffing.
constexpr Code kMcbpcIntraCodes[] = {{1,1},{1,3},{2,3},{3,3},{1,4},{1,6},{2,6},{3,6},{1,9}};
const Vlc<9> kMcbpcIntra(kMcbpcIntraCodes);
constexpr Code kMcbpcInterCodes[] = {{1,1},{3,4},{2,4},{5,6},{3,3},{7,7},{6,7},{5,9},{2,3},{5,7},{4,7},{5,8},
                                     {3,5},{4,8},{3,8},{3,7},{4,6},{4,9},{3,9},{2,9},{1,9}};
const Vlc<9> kMcbpcInter(kMcbpcInterCodes);
// CBPY of an intra macroblock.
constexpr Code kCbpyCodes[] = {{3,4},{5,5},{4,5},{9,4},{3,5},{7,4},{2,6},{11,4},{2,5},{3,6},{5,4},{10,4},{4,4},{8,4},{6,4},{3,2}};
const Vlc<6> kCbpy(kCbpyCodes);
// A motion code's magnitude, 0 to 32.
constexpr Code kMotionCodes[] = {
    {1,1},{1,2},{1,3},{1,4},{3,6},{5,7},{4,7},{3,7},{11,9},{10,9},{9,9},{17,10},{16,10},{15,10},{14,10},{13,10},{12,10},
    {11,10},{10,10},{9,10},{8,10},{7,10},{6,10},{5,10},{4,10},{7,11},{6,11},{5,11},{4,11},{3,11},{2,11},{3,12},{2,12}};
const Vlc<12> kMotion(kMotionCodes);
// dct_dc_size.
constexpr Code kDcLumaCodes[] = {{3,3},{3,2},{2,2},{2,3},{1,3},{1,4},{1,5},{1,6},{1,7},{1,8},{1,9},{1,10},{1,11}};
const Vlc<11> kDcLuma(kDcLumaCodes);
constexpr Code kDcChromaCodes[] = {{3,2},{2,2},{1,2},{1,3},{1,4},{1,5},{1,6},{1,7},{1,8},{1,9},{1,10},{1,11},{1,12}};
const Vlc<12> kDcChroma(kDcChromaCodes);

// A scan: the coefficient each raster position takes (figure 7-4).
using Scan = std::array<std::uint8_t, 64>;
constexpr Scan kZigzag = {0,1,5,6,14,15,27,28,2,4,7,13,16,26,29,42,3,8,12,17,25,30,41,43,9,11,18,24,31,40,44,53,
                          10,19,23,32,39,45,52,54,20,22,33,38,46,51,55,60,21,34,37,47,50,56,59,61,35,36,48,49,57,58,62,63};
constexpr Scan kAlternateHorizontal = {0,1,2,3,10,11,12,13,4,5,8,9,17,16,15,14,6,7,19,18,26,27,28,29,20,21,24,25,30,31,32,33,
                                       22,23,34,35,42,43,44,45,36,37,40,41,46,47,48,49,38,39,50,51,56,57,58,59,52,53,54,55,60,61,62,63};
constexpr Scan kAlternateVertical = {0,4,6,20,22,36,38,52,1,5,7,21,23,37,39,53,2,8,19,24,34,40,50,54,3,9,18,25,35,41,51,55,
                                     10,17,26,30,42,46,56,60,11,16,27,31,43,47,57,61,12,15,28,32,44,48,58,62,13,14,29,33,45,49,59,63};

int dc_scaler(int quant, bool luma) {
    if (quant < 5)
        return 8;
    if (luma)
        return quant < 9 ? 2 * quant : quant < 25 ? quant + 8 : 2 * quant - 16;
    return quant < 25 ? (quant + 13) / 2 : quant - 6;
}
}  // namespace

// The firmware leaves a unit's trailing zero bytes out, and a short header's last codes may
// lie in them: the data goes on in zeros.
void M4vUnit::load(std::span<const std::uint8_t> stream) {
    std::vector<std::uint8_t> padded(stream.begin(), stream.end());
    padded.resize(padded.size() + 4);
    bits_ = StreamBits(padded, false);
}

bool M4vUnit::write(unsigned index, std::uint32_t value) {
    switch (index) {
    case 0:  // short header, resync markers disabled, quantiser
        if (value & ~0x001F'0101u)
            return false;
        short_header_ = value & 1;
        picture_quant_ = value >> 16;
        return true;
    case 1:  // coding type, intra DC VLC threshold, fcode
        if (value & ~0x0007'0701u || (value & 3) > 1)
            return false;
        coding_ = value & 3;
        threshold_ = value >> 8 & 7;
        fcode_ = value >> 16;
        return true;
    case 2:
        packet(value);
        return true;
    case 3:
        return value == 0;
    }
    return false;
}

// A video packet begins: nothing before it predicts anything.
void M4vUnit::packet(std::uint32_t where) {
    width_ = where & 0xFF;
    column_ = where >> 8 & 0xFF;
    quant_ = picture_quant_;
    above_.assign(width_, kNoEdge);
    left_ = corner_ = kNoEdge;
}

void M4vUnit::Cursor::put(std::int16_t value) {
    *at++ = static_cast<std::uint8_t>(value);
    *at++ = static_cast<std::uint8_t>(value >> 8);
}

bool M4vUnit::run(std::uint32_t count, std::uint32_t row_left, const Rows& rows, Result& result) {
    if (column_ >= width_ || row_left != width_ - column_ || quant_ == 0 || (coding_ && fcode_ == 0))
        return false;
    const std::size_t began = bits_.position();
    std::uint32_t status = kGoesOn, left = count;
    std::array<Cursor, kTables> out;
    unsigned row = 0;
    bool new_row = true;
    try {
        while (left > 0 && status == kGoesOn) {
            if (new_row) {
                // What a macroblock can put into each table at most.
                constexpr std::size_t kMost[kTables] = {8, 16, 4 * 128, 128, 128};
                for (unsigned i = 0; i < kTables; i++) {
                    const std::span<std::uint8_t> to = rows(i, row);
                    if (to.size() < width_ * kMost[i])
                        return false;
                    out[i] = {to.data()};
                }
                new_row = false;
            }
            macroblock(out);
            left--;
            if (++column_ == width_) {
                column_ = 0;
                left_ = corner_ = kNoEdge;
                row++;
                new_row = true;
            }
            if (packet_ends())
                status = left ? kEndedWithin : kEndedAtLast;
        }
    } catch (const BrokenStream&) {
        status = kBroken;
    }
    result = {status, left, static_cast<std::uint32_t>(bits_.position() - began)};
    return true;
}

// Stuffing (a zero and ones to the byte's end) and then a resync marker, a start code or the
// end of the data.
bool M4vUnit::packet_ends() const {
    const unsigned stuffing = 8 - bits_.position() % 8;
    if (bits_.peek(stuffing) != (1u << (stuffing - 1)) - 1)
        return false;
    const unsigned marker = coding_ ? 16 + fcode_ : 17;
    const auto after = [&](unsigned count) { return bits_.peek(stuffing + count) & ((1u << count) - 1); };
    return after(23) == 0 || after(marker) == 1;
}

void M4vUnit::macroblock(std::array<Cursor, kTables>& out) {
    unsigned type = kStuffing, cbpc = 0;
    while (type == kStuffing) {
        if (coding_ && bits_.read(1)) {
            type = kNotCoded;
            break;
        }
        const int symbol = (coding_ ? kMcbpcInter : kMcbpcIntra).read(bits_);
        if (symbol == (coding_ ? 20 : 8))
            continue;
        type = coding_ ? symbol >> 2 : kIntra + (symbol >> 2);
        cbpc = symbol & 3;
    }
    const bool intra = type == kIntra || type == kIntraQ;
    bool predicted = false;  // ac_pred_flag
    unsigned coded = 0;
    int change = 0;
    const unsigned before = quant_;
    if (type != kNotCoded) {
        if (intra && !short_header_)
            predicted = bits_.read(1);
        const int cbpy = kCbpy.read(bits_);
        coded = static_cast<unsigned>(intra ? cbpy : 15 - cbpy) << 2 | cbpc;
        if (type == kInterQ || type == kIntraQ) {
            constexpr int kChange[4] = {-1, -2, 1, 2};
            change = kChange[bits_.read(2)];
            quant_ = static_cast<unsigned>(std::clamp(static_cast<int>(quant_) + change, 1, 31));
        }
    }
    const unsigned vectors = type == kInter || type == kInterQ ? 1 : type == kInter4v ? 4 : 0;
    for (unsigned i = 0; i < 2 * vectors; i++)
        out[1].put(motion_component());
    // The quantiser that picks the DC's code is the one before this macroblock's dquant.
    const bool dc_as_tcoef =
        intra && !short_header_ && threshold_ && (threshold_ == 7 || before >= 2 * threshold_ + 11);

    Edge& above = above_[column_];
    std::array<std::int16_t, 6> dc;
    dc.fill(kNoDc);
    unsigned ac_coded = 0, dc_coded = 0, blocks = coded;
    for (unsigned n = 0; n < 6 && type != kNotCoded; n++) {
        const unsigned bit = 1u << (5 - n);
        std::array<std::int32_t, 64> block{};
        if (intra && !dc_as_tcoef) {
            if (short_header_) {
                const std::uint32_t value = bits_.read(8);
                if (value == 0 || value == 128)
                    throw BrokenStream{};
                block[0] = value == 255 ? 128 : static_cast<std::int32_t>(value);
            } else {
                block[0] = dc_differential(n < 4);
            }
        }
        if (coded & bit && !coefficients(block, intra, intra && !dc_as_tcoef))
            throw BrokenStream{};
        const Scan* scan = &kZigzag;
        if (intra && !short_header_) {
            // The DC is predicted from the block to the left (A) or above (C), by the one
            // between (B); the tables keep the differential, and the scan follows the choice.
            std::int16_t a, b, c;
            switch (n) {
            case 0: a = left_[0], b = corner_[1], c = above[0]; break;
            case 1: a = dc[0], b = above[0], c = above[1]; break;
            case 2: a = left_[1], b = left_[0], c = dc[0]; break;
            case 3: a = dc[2], b = dc[0], c = dc[1]; break;
            default: a = left_[n - 2], b = corner_[n - 2], c = above[n - 2]; break;
            }
            const bool from_above = std::abs(a - b) < std::abs(b - c);
            const int scaler = dc_scaler(quant_, n < 4);
            const int value = block[0] + ((from_above ? c : a) + scaler / 2) / scaler;
            dc[n] = static_cast<std::int16_t>(std::clamp(std::clamp(value, -2048, 2047) * scaler, -2048, 2047));
            if (predicted)
                scan = from_above ? &kAlternateHorizontal : &kAlternateVertical;
        }
        const bool has_dc = block[0] != 0;
        const bool has_ac = std::any_of(block.begin() + 1, block.end(), [](std::int32_t v) { return v != 0; });
        dc_coded |= has_dc ? bit : 0;
        ac_coded |= has_ac ? bit : 0;
        blocks |= has_dc || has_ac ? bit : 0;
        // In raster order: all 64, or the DC in four.
        Cursor& to = out[n < 4 ? 2 : n - 1];
        if (has_ac) {
            for (unsigned i = 0; i < 64; i++)
                to.put(static_cast<std::int16_t>(block[(*scan)[i]]));
        } else if (has_dc || intra) {
            to.put(static_cast<std::int16_t>(block[0]));
            for (unsigned i = 1; i < 4; i++)
                to.put(0);
        }
    }
    corner_ = above;
    above = {dc[2], dc[3], dc[4], dc[5]};
    left_ = {dc[1], dc[3], dc[4], dc[5]};

    const std::uint8_t record[8] = {std::uint8_t(type), std::uint8_t(change), std::uint8_t(predicted), 0,
                                    std::uint8_t(blocks), std::uint8_t(ac_coded), std::uint8_t(dc_coded), 0};
    out[0].at = std::copy(std::begin(record), std::end(record), out[0].at);
}

// A block's TCOEF events from scan position `first` on; false past the block's end.
bool M4vUnit::coefficients(std::array<std::int32_t, 64>& block, bool intra, unsigned first) {
    const unsigned table = intra && !short_header_;
    const auto symbol = [&](unsigned index) {
        if (index == kEscape)
            throw BrokenStream{};
        return kTcoef[table].symbol[index];
    };
    unsigned at = first;
    for (;;) {
        unsigned last, run, index = kTcoefVlc[table].read(bits_);
        int level;
        if (index != kEscape) {
            const Coefficient c = symbol(index);
            last = c.last, run = c.run;
            level = bits_.read(1) ? -c.level : c.level;
        } else if (short_header_) {  // fixed length: last, run and a signed level
            last = bits_.read(1);
            run = bits_.read(6);
            level = static_cast<std::int8_t>(bits_.read(8));
            if (level == 0 || level == -128)
                throw BrokenStream{};
        } else if (!bits_.read(1)) {  // the level past the run's largest
            const Coefficient c = symbol(kTcoefVlc[table].read(bits_));
            last = c.last, run = c.run;
            const int m = c.level + kLevels[table].most[c.last][c.run];
            level = bits_.read(1) ? -m : m;
        } else if (!bits_.read(1)) {  // the run past the level's longest
            const Coefficient c = symbol(kTcoefVlc[table].read(bits_));
            last = c.last;
            run = c.run + kTcoef[table].longest[c.last][c.level] + 1;
            level = bits_.read(1) ? -c.level : c.level;
        } else {  // all of it in fixed length, between marker bits
            last = bits_.read(1);
            run = bits_.read(6);
            const bool before = bits_.read(1);
            level = static_cast<int>(bits_.read(12));
            if (level >= 2048)
                level -= 4096;
            if (!bits_.read(1) || !before || level == 0 || level == -2048)
                throw BrokenStream{};
        }
        at += run;
        if (at >= block.size())
            return false;
        block[at++] = level;
        if (last)
            return true;
    }
}

std::int32_t M4vUnit::dc_differential(bool luma) {
    const unsigned size = luma ? kDcLuma.read(bits_) : kDcChroma.read(bits_);
    if (size == 0)
        return 0;
    const std::int32_t code = static_cast<std::int32_t>(bits_.read(size));
    if (size > 8 && !bits_.read(1))  // marker_bit
        throw BrokenStream{};
    return code >> (size - 1) ? code : code - (1 << size) + 1;
}

std::int16_t M4vUnit::motion_component() {
    const int magnitude = kMotion.read(bits_);
    if (magnitude == 0)
        return 0;
    const bool negative = bits_.read(1);
    const unsigned shift = fcode_ - 1;
    const int value = ((magnitude - 1) << shift) + static_cast<int>(shift ? bits_.read(shift) : 0) + 1;
    return static_cast<std::int16_t>(negative ? -value : value);
}

}  // namespace vitaemu
