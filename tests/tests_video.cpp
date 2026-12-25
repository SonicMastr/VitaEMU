// Venezia's macroblock unit, with slices written by hand: docs/hardware/venezia-video.md.
#include <memory>
#include <string_view>
#include <vector>

#include "core/bus.h"
#include "hw/venezia/video_unit.h"
#include "test_util.h"

using namespace vitaemu;

namespace {
constexpr unsigned kWidth = 2;

struct BitWriter {
    std::vector<std::uint8_t> bytes;
    unsigned used = 0;  // of the last byte

    BitWriter& bit(unsigned b) {
        if (used == 0)
            bytes.push_back(0);
        bytes.back() = static_cast<std::uint8_t>(bytes.back() | (b & 1) << (7 - used));
        used = (used + 1) & 7;
        return *this;
    }
    BitWriter& code(std::string_view bits) {
        for (char c : bits)
            if (c != ' ')
                bit(c == '1');
        return *this;
    }
    BitWriter& number(std::uint32_t value, unsigned count) {
        while (count-- > 0)
            bit(value >> count);
        return *this;
    }
    BitWriter& ue(std::uint32_t value) {
        unsigned n = 0;
        while ((value + 1) >> (n + 1))
            n++;
        return number(0, n).number(value + 1, n + 1);
    }
    BitWriter& se(int value) { return ue(value > 0 ? static_cast<unsigned>(2 * value - 1) : static_cast<unsigned>(-2 * value)); }
    BitWriter& align() {
        while (used)
            bit(0);
        return *this;
    }
    std::vector<std::uint8_t> end() {
        bit(1);
        return align().bytes;
    }
};

// The unit as the firmware uses it, with the eleven tables a page each for a row.
struct Unit {
    static constexpr Addr kRam = 0x4000'0000, kStream = kRam, kDescriptors = kRam + 0x800, kTables = kRam + 0x1'0000;
    static constexpr std::uint32_t kRow = 0x1000, kTable = 0x4000;
    Bus bus;
    std::shared_ptr<Ram> ram = std::make_shared<Ram>(0x8'0000);
    unsigned interrupts = 0;
    bool line = false;
    VideoUnit unit{bus, [this](bool level) { interrupts += level && !line, line = level; }};

    Unit() { bus.map_ram(kRam, ram, 0, 0x8'0000, "ram"); }
    void set(unsigned r, std::uint32_t v) { unit.write(r * 4, 4, v); }
    std::uint32_t get(unsigned r) { return unit.read(r * 4, 4); }
    bool refuses(unsigned r, std::uint32_t v) {
        try {
            set(r, v);
            return false;
        } catch (const UnmappedOffset&) {
            return true;
        }
    }
    bool heard() {  // an interrupt, taken as the firmware takes it
        const bool was = line && get(0x14) != 0;
        set(0x14, 0);
        return was && !line;
    }
    void put(Addr at, std::initializer_list<std::uint32_t> words) {
        for (std::uint32_t w : words) {
            CHECK(bus.write(at, 4, w));
            at += 4;
        }
    }
    // A slice whose data begin at bit `offset` of the second byte, in one piece or two.
    void slice(AvcSlice::Type type, unsigned references, unsigned column, const std::vector<std::uint8_t>& bytes, unsigned offset, std::size_t first = 0) {
        CHECK(bus.write_block(kStream, bytes));
        set(0x00, 1);
        set(0x03, 7);
        set(0x04, 0xF0000);
        set(0x80, 1);
        set(0x83, (kWidth - 1) << 8 | 1u << 24);
        set(0x84, 0);
        for (unsigned i = 0; i < 11; i++) {
            set(0x42 + 2 * i, kTables + i * kTable);
            set(0x43 + 2 * i, kRow);
        }
        set(0x40, kWidth - column);
        set(0x85, static_cast<std::uint32_t>(type) << 24 | references);
        set(0x86, column << 16);
        const auto size = static_cast<std::uint32_t>(bytes.size());
        if (first) {
            put(kDescriptors, {kDescriptors + 0x20, 0, kStream, static_cast<std::uint32_t>(first)});
            put(kDescriptors + 0x20, {0, 2, kStream + static_cast<std::uint32_t>(first), size - static_cast<std::uint32_t>(first)});
        } else {
            put(kDescriptors, {0, 2, kStream, size});
        }
        set(0x08, kDescriptors);
        set(0x07, 6);
        CHECK(heard());
        set(0x07, (offset + 7) << 8);
        CHECK(heard());
        set(0x0D, 0);
    }
    std::uint32_t run(std::uint32_t count) {
        set(0x08, count);
        set(0x07, 16);
        CHECK(heard());
        return get(0x0A);
    }
    const std::uint8_t* table(unsigned i, unsigned row = 0) { return bus.ram(kTables + i * kTable + row * kRow, kRow); }
    int half(unsigned i, unsigned at) {
        const std::uint8_t* p = table(i) + 2 * at;
        return static_cast<std::int16_t>(p[0] | p[1] << 8);
    }
    bool info(unsigned mb, std::initializer_list<int> expected, unsigned row = 0) {
        const std::uint8_t* p = table(0, row) + 16 * mb;
        for (int e : expected)
            if (*p++ != static_cast<std::uint8_t>(e))
                return false;
        return true;
    }
};

// An intra macroblock with one block of coefficients, and one of plain samples.
void video_intra() {
    BitWriter w;
    w.number(0x65, 8).number(5, 3);
    w.ue(0);                               // I_NxN
    w.code("1 0101").number(0x3FFF, 14);   // the first as predicted, the second mode 5, the rest as predicted
    w.ue(2).ue(29).se(-2);                 // chroma mode 2; pattern 1: the first quarter; the quantiser
    w.code("000100 1 001 100 10");         // two coefficients: -1 last, then 3; three zeros, one between
    w.code("011 00 111").code("011 00 111").code("11");  // two ones, twice; none, between those two
    w.ue(25).align();                      // samples
    for (unsigned i = 0; i < 384; i++)
        w.number(i & 0xFF, 8);
    Unit u;
    u.slice(AvcSlice::kI, 0, 0, w.end(), 3, 20);
    CHECK(u.run(2) == 3 && u.get(0x0B) == 0);
    CHECK(u.info(0, {0, 0, 1, 0, 0, 0, 0, 0, -2, 0, 0, 0, 7, 0, 0, 0}));
    CHECK(u.info(1, {0, 25, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}));
    CHECK(u.table(1)[0] == 0xFF && u.table(1)[1] == 5 && u.table(1)[2] == 0xFF && u.table(1)[15] == 0xFF && u.table(1)[16] == 0);
    CHECK(u.table(2)[0] == 2 && u.table(2)[1] == 0);
    for (unsigned i = 0; i < 64; i++)
        CHECK(u.half(5, i) == (i == 4 ? 3 : i == 5 ? -1 : i / 2 == 8 || i / 2 == 16 ? 1 : 0));
    CHECK(u.table(8)[0] == 0 && u.table(8)[255] == 255 && u.table(8)[256] == 0);
    CHECK(u.table(9)[0] == 0 && u.table(9)[63] == 63 && u.table(10)[0] == 64 && u.table(10)[63] == 127);
    // The bits: of the slice's data, with those that fill up the byte before the samples.
    CHECK(u.get(0x0D) == 8 * (w.bytes.size() - 2) - 3);
}

// Skipped macroblocks and one with two halves, over two rows; the slice ends with them.
void video_between() {
    BitWriter w;
    w.number(0x41, 8);
    w.ue(1).ue(1).code("1 0").se(3).se(-1).se(0).se(2).ue(0).ue(2);
    const std::vector<std::uint8_t> bytes = w.end();
    Unit u;
    u.slice(AvcSlice::kP, 1 << 8, 0, bytes, 0);
    CHECK(u.run(6) == 1 && u.get(0x0B) == 2);  // two more were asked for than there are
    CHECK(u.info(0, {1, 0, 0}) && u.info(1, {0, 1, 0}) && u.info(0, {1, 0, 0}, 1) && u.info(1, {1, 0, 0}, 1) && u.info(0, {0}, 2));
    CHECK(u.table(3)[0] == 0 && u.table(3)[1] == 1);
    CHECK(u.half(4, 0) == 3 && u.half(4, 1) == -1 && u.half(4, 2) == 0 && u.half(4, 3) == 2 && u.half(4, 4) == 0);
    // In runs of its own the same, one row at a time.
    u.slice(AvcSlice::kP, 1 << 8, 0, bytes, 0);
    CHECK(u.run(2) == 0 && u.get(0x0B) == 0);
    CHECK(u.run(2) == 3 && u.get(0x0B) == 0);
    CHECK(u.run(2) == 129 && u.get(0x0B) == 2);  // there is no more

    // Two lists: halves of the first and of the second.
    BitWriter b;
    b.number(1, 8).ue(0).ue(8).ue(2).ue(3).se(1).se(2).se(-3).se(4).ue(0);
    u.slice(AvcSlice::kB, 2 << 8 | 2, 1, b.end(), 0);
    CHECK(u.run(1) == 3 && u.info(0, {0, 8, 0}));
    CHECK(u.table(3)[0] == 2 && u.table(3)[5] == 3);
    CHECK(u.half(4, 0) == 1 && u.half(4, 1) == 2 && u.half(4, 2) == -3 && u.half(4, 3) == 4);
}

void video_bits() {
    // 00 00 03 is 00 00; the last one and what follows it are no data.
    const std::uint8_t bytes[] = {0x12, 0, 0, 3, 0x01, 0x80, 0};
    StreamBits plain(bytes, false), escaped(bytes, true);
    plain.skip(24);
    escaped.skip(24);
    CHECK(plain.peek(8) == 3 && escaped.peek(32) == 0x01800000);
    CHECK(escaped.read(8) == 1 && !escaped.more());
    bool broken = false;
    try {
        escaped.read(1);
    } catch (const BrokenStream&) {
        broken = true;
    }
    CHECK(broken);
    BitWriter w;
    w.ue(0).ue(7).se(5).se(-5).ue(0xFFFE).bit(1);
    StreamBits codes(w.end(), true);
    CHECK(codes.ue() == 0 && codes.ue() == 7 && codes.se() == 5 && codes.se() == -5 && codes.ue() == 0xFFFE && codes.more());
}

// A slice with less in it than the skip to its data goes over.
void video_hardly_there() {
    Unit u;
    u.slice(AvcSlice::kI, 0, 0, {0x65, 0x80}, 7);
    CHECK(u.run(4) == 129 && u.get(0x0B) == 4);
}

void video_stops() {
    Unit u;
    const auto unreadable = [&](unsigned r) {
        try {
            u.get(r);
            return false;
        } catch (const UnmappedOffset&) {
            return true;
        }
    };
    CHECK(unreadable(1) && unreadable(4) && u.get(0x0A) == 0);
    CHECK(u.refuses(0x04, 0xF0002) && u.refuses(0x04, 0xF0101));
    CHECK(u.refuses(0x84, 1 << 8));                               // the 8x8 transform
    CHECK(u.refuses(0x58, 0) && u.refuses(0x87, 0));
    CHECK(u.refuses(0x07, 1) && u.refuses(0x07, 0x700));  // no such command, and a slice that was not set
    u.set(0x08, 0x1000);
    CHECK(u.refuses(0x07, 6));  // no descriptor there
    u.put(Unit::kDescriptors, {0, 2, 0x1000, 16});
    u.set(0x08, Unit::kDescriptors);
    CHECK(u.refuses(0x07, 6) && u.interrupts == 0);  // no stream there
    u.put(Unit::kDescriptors, {Unit::kDescriptors, 0, Unit::kDescriptors, 0});
    CHECK(u.refuses(0x07, 6));  // a chain without an end
}
}  // namespace

void register_video_tests(std::map<std::string, std::function<void()>>& tests) {
    tests["video_intra"] = video_intra;
    tests["video_between"] = video_between;
    tests["video_bits"] = video_bits;
    tests["video_stops"] = video_stops;
    tests["video_hardly_there"] = video_hardly_there;
}
