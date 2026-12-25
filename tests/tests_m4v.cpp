// The macroblock unit's MPEG-4 mode, with streams written code by code (ISO/IEC 14496-2).
#include <memory>
#include <string>
#include <vector>

#include "core/bus.h"
#include "hw/venezia/video_unit.h"
#include "test_util.h"

using namespace vitaemu;

namespace {
constexpr Addr kAt = 0x1000'0000, kDescriptor = kAt, kData = kAt + 0x100, kTables = kAt + 0x1000;
constexpr std::uint32_t kTableSize = 0x1000;  // each table's two rows of 0x800
constexpr unsigned kRecords = 0, kVectors = 1, kLuma = 2, kCr = 4;

struct Unit {
    Bus bus;
    std::shared_ptr<Ram> ram = std::make_shared<Ram>(0x10000);
    std::unique_ptr<VideoUnit> unit;

    Unit() {
        bus.map_ram(kAt, ram, 0, ram->bytes().size(), "ram");
        unit = std::make_unique<VideoUnit>(bus, [](bool) {});
        set(0x00, 1);
        set(0x04, 0xF0001);
        for (unsigned i = 0; i < 5; i++) {
            set(0x42 + 2 * i, kTables + i * kTableSize);
            set(0x43 + 2 * i, 0x800);
        }
    }
    void set(unsigned index, std::uint32_t value) { unit->write(4 * index, 4, value); }
    std::uint32_t get(unsigned index) { return unit->read(4 * index, 4); }
    void word(Addr at, std::uint32_t value) { CHECK(bus.write(at, 4, value)); }

    // Loads the bits (spaces ignored, zeros up to the byte), less `drop` bytes at the end.
    void load(const std::string& bits, unsigned drop = 0) {
        std::vector<std::uint8_t> bytes;
        unsigned n = 0;
        for (char c : bits) {
            if (c == ' ')
                continue;
            if (n % 8 == 0)
                bytes.push_back(0);
            bytes.back() |= static_cast<std::uint8_t>((c == '1' ? 1 : 0) << (7 - n++ % 8));
        }
        bytes.resize(bytes.size() - drop);
        std::copy(bytes.begin(), bytes.end(), bus.ram(kData, bytes.size()));
        const std::uint32_t words[4] = {0, 2, kData, static_cast<std::uint32_t>(bytes.size())};
        for (unsigned i = 0; i < 4; i++)
            word(kDescriptor + 4 * i, words[i]);
        set(0x08, kDescriptor);
        set(0x07, 6);
    }
    // The registers of a packet that begins the picture: `width` macroblocks in a row.
    void packet(unsigned width, unsigned quant, std::uint32_t vop, bool short_header = false) {
        set(0xC0, quant << 16 | (short_header ? 1u : 0u));
        set(0xC1, vop);
        set(0xC2, width);
        set(0xC3, 0);
        set(0x40, width);
    }
    void run(std::uint32_t count) {
        set(0x08, count);
        set(0x07, 16);
    }
    std::vector<std::uint8_t> record(unsigned row, unsigned n) {
        const std::uint8_t* at = bus.ram(kTables + row * 0x800 + 8 * n, 8);
        return {at, at + 8};
    }
    int value(unsigned table, unsigned n, unsigned row = 0) {
        const std::uint8_t* at = bus.ram(kTables + table * kTableSize + row * 0x800 + 2 * n, 2);
        return static_cast<std::int16_t>(at[0] | at[1] << 8);
    }
    // Every value of `count` from `first` is zero but those given.
    bool block(unsigned table, unsigned first, unsigned count, std::map<unsigned, int> given, unsigned row = 0) {
        for (unsigned i = 0; i < count; i++)
            if (value(table, first + i, row) != (given.count(i) ? given[i] : 0))
                return false;
        return true;
    }
};
using Record = std::vector<std::uint8_t>;

std::size_t count_bits(const std::string& bits) {
    std::size_t n = 0;
    for (char c : bits)
        n += c != ' ';
    return n;
}
// The bits and the stuffing that ends a packet: a zero and ones up to the byte's end.
std::string stuffed(const std::string& bits) { return bits + "0" + std::string(7 - count_bits(bits) % 8, '1'); }

// Two intra macroblocks of an I-VOP: dquant, a coded block's scan by the DC's prediction, a
// DC of four, MCBPC stuffing, and the packet's end at the end of the data.
void m4v_intra() {
    Unit u;
    const std::string first = "0001 1 00010 11  10 11 100 01111  011 011 011 11 11",
                      second = "000000001 1 0 0011  110 011 011 011 11 11";
    u.load(stuffed(first + second));
    u.packet(2, 6, 0);
    u.run(2);
    CHECK(u.get(0x0A) == 3 && u.get(0x0B) == 0);
    CHECK(u.get(0x0D) == count_bits(first + second));
    CHECK((u.record(0, 0) == Record{4, 2, 1, 0, 32, 32, 32, 0}));
    CHECK((u.record(0, 1) == Record{3, 0, 0, 0, 32, 0, 32, 0}));
    // Predicted from the left: the alternate vertical scan.
    CHECK(u.block(kLuma, 0, 64, {{0, 3}, {8, 1}, {16, -1}}));
    CHECK(u.block(kLuma, 64, 3 * 4, {}));
    CHECK(u.block(kLuma, 64 + 3 * 4, 4 * 4, {{0, -1}}));
    CHECK(u.block(kCr, 0, 2 * 4, {}));
    u.set(0x14, 0);
    u.set(0x0D, 0);
    CHECK(u.get(0x0D) == 0);
}

// The DC above decides the scan, one row to the next.
void m4v_predicts() {
    Unit u;
    u.load(stuffed("1 1 0011  011 011 1011 011 11 11"
                   "1 1 00010  011 01110  011 011 011 11 11"));
    u.packet(1, 8, 0);
    u.run(2);
    CHECK(u.get(0x0A) == 3 && u.get(0x0B) == 0);
    CHECK((u.record(1, 0) == Record{3, 0, 1, 0, 32, 32, 0, 0}));
    CHECK(u.block(kLuma, 0, 64, {{1, 1}}, 1));

    // The row above ended with a DC far from the one below it: that is not to this one's left.
    Unit v;
    v.load(stuffed("1 1 0011  011 010111 1011 011 11 11"
                   "1 1 00010  011 01110  011 011 011 11 11"));
    v.packet(1, 8, 0);
    v.run(2);
    CHECK(v.get(0x0A) == 3 && v.get(0x0B) == 0);
    CHECK(v.block(kLuma, 0, 64, {{1, 1}}, 1));
}

// intra_dc_vlc_thr 13: by the quantiser before dquant, from the picture's first on, as on a dev kit.
void m4v_dc_as_tcoef() {
    Unit u;
    u.load(stuffed("0001 0 0011 11  011 011 011 011 11 11   0001 0 00010 01  01110"));
    u.packet(2, 12, 1 << 8);
    u.run(2);
    CHECK(u.get(0x0A) == 3 && u.get(0x0B) == 0);
    CHECK((u.record(0, 1) == Record{4, 0xFE, 0, 0, 32, 0, 32, 0}));
    CHECK(u.block(kLuma, 4 * 4, 4 * 4, {{0, 1}}));
}

// A P-VOP: a macroblock not coded, one vector and four (fcode 2), and a resync marker that
// ends the packet within the run; then the three escapes in the next packet.
void m4v_inter() {
    Unit u;
    const std::string vectors = "1  0 1 11 001 1 1 1  0 010 11 1 1 1 1 1 1 01 0 0 1";
    const std::string escapes = " 0 1 1011 1 1  0000011 0 10 0  0000011 10 10 1  0000011 11 1 000010 1 111011010100 1";
    // Stuffing (to the byte), the resync marker, then the next packet's data.
    const std::size_t bits = count_bits(vectors);
    const std::string marker = std::string(17, '0') + "1";
    const std::size_t header = count_bits(stuffed(vectors)) - bits + marker.size();
    u.load(stuffed(stuffed(vectors) + marker + escapes));
    u.packet(3, 5, 1 | 2 << 16);
    u.run(6);
    CHECK(u.get(0x0A) == 1 && u.get(0x0B) == 3 && u.get(0x0D) == bits);
    CHECK((u.record(0, 0) == Record{9, 0, 0, 0, 0, 0, 0, 0}));
    CHECK((u.record(0, 1) == Record{0, 0, 0, 0, 0, 0, 0, 0}));
    CHECK((u.record(0, 2) == Record{2, 0, 0, 0, 0, 0, 0, 0}));
    CHECK(u.block(kVectors, 0, 10, {{0, -4}, {8, 1}}));
    // The firmware reads the header itself; the unit skips to the data.
    u.set(0x07, static_cast<std::uint32_t>(header - 1) << 8);
    u.set(0x0D, 0);
    u.packet(1, 5, 1 | 2 << 16);
    u.run(1);
    CHECK(u.get(0x0A) == 3 && u.get(0x0B) == 0);
    // Inter, the first luma block coded: a level past LMAX, a run past RMAX, all fixed.
    CHECK((u.record(0, 0) == Record{0, 0, 0, 0, 32, 32, 32, 0}));
    CHECK(u.block(kLuma, 0, 64, {{0, 13}, {7, -1}, {28, -300}}));
}

// The short video header: DCs of 8 bits, its own escape, and a last byte of zeros that the
// firmware does not load.
void m4v_short_header() {
    Unit u;
    u.load("1 00010  11111111 0000011 1 000000 10000001  00010000 00010000 00010000 00010000 00010000", 1);
    u.packet(1, 4, 0, true);
    u.run(1);
    CHECK(u.get(0x0A) == 0 && u.get(0x0B) == 0);
    CHECK(u.block(kLuma, 0, 64, {{0, 128}, {1, -127}}));
    CHECK(u.block(kCr, 0, 4, {{0, 16}}));
}

void m4v_stops() {
    {  // a code no table has: the unit reports it
        Unit u;
        u.load("000000000 000000000");
        u.packet(1, 6, 0);
        u.run(1);
        CHECK(u.get(0x0A) == 129 && u.get(0x0B) == 1);
    }
    Unit u;
    u.load("1 0 0011 011 011 011 011 11 11 0");
    const auto stops = [&](unsigned index, std::uint32_t value) {
        return throws<UnmappedOffset>([&] { u.set(index, value); });
    };
    CHECK(stops(0xC0, 1u << 21) && stops(0xC1, 2) && stops(0xC3, 1) && stops(0xC4, 0));
    CHECK(stops(0x07, 16));  // no packet
    u.packet(2, 6, 0);
    u.set(0x40, 1);  // not what is left of the packet's row
    CHECK(stops(0x07, 16));
    u.set(0x40, 2);
    u.set(0x47, 512);  // a luma row too short for two macroblocks
    u.set(0x08, 1);
    CHECK(stops(0x07, 16));
}

// After a broken packet the firmware resets the unit and goes on with the next: it sets where the tables are, but neither
// the mode nor how large they are.
void m4v_reset() {
    Unit u;
    u.load("0000 0000 0000 0000");
    u.packet(1, 6, 0);
    u.run(1);
    CHECK(u.get(0x0A) == 129 && u.get(0x0B) == 1);
    u.set(0x14, 0);
    u.set(0x00, 1);
    CHECK(u.get(0x0A) == 0 && u.get(0x0B) == 0 && u.get(0x0D) == 0);
    for (unsigned i = 0; i < 5; i++)
        u.set(0x42 + 2 * i, kTables + i * kTableSize);
    u.load(stuffed("1 0 0011  011 011 011 011 11 11"));
    u.packet(1, 6, 0);
    u.run(1);
    CHECK(u.get(0x0A) == 3 && (u.record(0, 0) == Record{3, 0, 0, 0, 0, 0, 0, 0}));

    // Looking for the next packet past the end of the data, it names one of -1 bytes: the unit reads on from there.
    u.load(stuffed("1 0 0011  011 011 011 011 11 11"));
    u.word(kDescriptor + 12, 0xFFFF'FFFF);
    u.set(0x07, 6);
    u.packet(1, 6, 0);
    u.run(1);
    CHECK(u.get(0x0A) == 3 && (u.record(0, 0) == Record{3, 0, 0, 0, 0, 0, 0, 0}));
}
}  // namespace

void register_m4v_tests(std::map<std::string, std::function<void()>>& tests) {
    tests["m4v_intra"] = m4v_intra;
    tests["m4v_predicts"] = m4v_predicts;
    tests["m4v_dc_as_tcoef"] = m4v_dc_as_tcoef;
    tests["m4v_inter"] = m4v_inter;
    tests["m4v_short_header"] = m4v_short_header;
    tests["m4v_stops"] = m4v_stops;
    tests["m4v_reset"] = m4v_reset;
}
