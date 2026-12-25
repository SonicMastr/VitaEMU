// An SD card at its contacts, and on a passive adapter in the memory card slot.
// docs/hardware/sd-adapter.md.
#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "hw/board/sd_card.h"
#include "hw/board/slot_adapter.h"
#include "hw/soc/msif.h"
#include "hw/soc/msif_lines.h"
#include "machine/vita_machine.h"
#include "test_util.h"

using namespace vitaemu;

namespace {

using Bits = std::vector<std::uint8_t>;
constexpr Picoseconds kMicro = 1'000'000;
constexpr std::uint32_t kSectors = 8192;

Bytes pattern(std::uint64_t lba) {
    Bytes out(kSectorSize);
    for (std::size_t i = 0; i < out.size(); i++)
        out[i] = static_cast<std::uint8_t>(i * 7 + lba * 31 + (i >> 8));
    return out;
}
std::shared_ptr<MemoryBlockDevice> filled(std::uint32_t sectors = kSectors) {
    auto file = std::make_shared<MemoryBlockDevice>(sectors);
    for (std::uint64_t lba = 0; lba < 8; lba++)
        file->write(lba, 1, pattern(lba));
    return file;
}
Bytes sector_of(BlockDevice& file, std::uint64_t lba) {
    Bytes out(kSectorSize);
    file.read(lba, 1, out);
    return out;
}

void put(Bits& bits, std::uint64_t value, unsigned count) {
    while (count--)
        bits.push_back(value >> count & 1);
}
Bits command_bits(unsigned index, std::uint32_t argument) {
    Bits b{0, 1};
    put(b, index, 6);
    put(b, argument, 32);
    put(b, SdCard::crc7(b), 7);
    b.push_back(1);
    return b;
}
Bits block_bits(ByteSpan data) {
    Bits b;
    for (const std::uint8_t byte : data)
        put(b, byte, 8);
    const std::uint16_t sum = SdCard::crc16(b);
    b.insert(b.begin(), 0);
    put(b, sum, 16);
    b.push_back(1);
    return b;
}
std::uint64_t number(const Bits& bits, std::size_t from, unsigned count) {
    std::uint64_t v = 0;
    for (std::size_t i = from; i < from + count; i++)
        v = v << 1 | bits.at(i);
    return v;
}

// A host with a clock and every line of the card to itself.
struct Socket {
    Diagnostics diag;
    std::shared_ptr<MemoryBlockDevice> file = filled();
    SdCard card{file, diag};
    Picoseconds now = 0, period = 50'000;
    Bits cmd, dat0;  // what the last clocks showed

    Socket() {
        card.set_power(true);
        clocks(80);
    }
    void clock(bool cmd_out = true, bool dat0_out = true) {
        const Pins out = card.pins();
        const auto level = [&](unsigned pin, bool mine) { return mine && (!(out.driven >> pin & 1) || (out.high >> pin & 1)); };
        const bool c = level(SdCard::kCmd, cmd_out), d = level(SdCard::kDat0, dat0_out);
        cmd.push_back(c);
        dat0.push_back(d);
        card.clock(static_cast<std::uint8_t>(0xE | c << SdCard::kCmd | (d ? 1 : 0)), now += period);
    }
    void clocks(unsigned n) {
        while (n--)
            clock();
    }
    void tell(const Bits& bits) {
        for (const std::uint8_t b : bits)
            clock(b != 0);
        cmd.clear();
        dat0.clear();
    }
    // The answer: 48 bits or 136; none: empty.
    Bits ask(unsigned index, std::uint32_t argument, unsigned size = 48) {
        tell(command_bits(index, argument));
        clocks(64);
        const auto start = std::find(cmd.begin(), cmd.end(), 0);
        if (start == cmd.end())
            return {};
        const std::size_t at = static_cast<std::size_t>(start - cmd.begin());
        CHECK(at == 8);
        while (cmd.size() < at + size)
            clock();
        return Bits(cmd.begin() + at, cmd.begin() + at + size);
    }
    std::uint32_t status(unsigned index, std::uint32_t argument) {
        const Bits a = ask(index, argument);
        CHECK(a.size() == 48 && number(a, 0, 8) == index && a.back() == 1);
        CHECK(number(a, 40, 7) == SdCard::crc7(Bits(a.begin(), a.begin() + 40)));
        return static_cast<std::uint32_t>(number(a, 8, 32));
    }
    std::uint32_t application(unsigned index, std::uint32_t argument, std::uint32_t rca) {
        CHECK(status(55, rca) & 0x20);
        const Bits a = ask(index, argument);
        return a.empty() ? 0 : static_cast<std::uint32_t>(number(a, 8, 32));
    }
    std::uint32_t begin() {  // to where it takes sectors; its address
        CHECK(ask(0, 0).empty());
        CHECK(status(8, 0x1AA) == 0x1AA);
        while (!(application(41, 0x40FF'8000, 0) >> 31))
            now += 5'000 * kMicro;
        CHECK(ask(2, 0, 136).size() == 136);
        const std::uint32_t rca = status(3, 0) & 0xFFFF'0000;
        CHECK((status(7, rca) >> 9 & 0xF) == 3);
        return rca;
    }
    // The next block on DAT0.
    Bytes block() {
        while (dat0.empty() || std::find(dat0.begin(), dat0.end(), 0) == dat0.end())
            clock();
        dat0.erase(dat0.begin(), std::find(dat0.begin(), dat0.end(), 0));
        while (dat0.size() < 1 + 4096 + 17)
            clock();
        Bytes out;
        for (unsigned i = 0; i < 512; i++)
            out.push_back(static_cast<std::uint8_t>(number(dat0, 1 + 8 * i, 8)));
        CHECK(number(dat0, 4097, 16) == SdCard::crc16(Bits(dat0.begin() + 1, dat0.begin() + 4097)) && dat0[4113] == 1);
        dat0.erase(dat0.begin(), dat0.begin() + 4114);
        return out;
    }
    unsigned give(const Bits& bits) {  // a block to it; what it says of that
        clocks(2);
        for (const std::uint8_t b : bits)
            clock(true, b != 0);
        dat0.clear();
        clocks(8);
        CHECK(dat0[0] == 1 && dat0[1] == 1 && dat0[2] == 0 && dat0[6] == 1);
        return static_cast<unsigned>(number(dat0, 3, 3));
    }
    unsigned until_ready() {
        unsigned n = 0;
        for (; !dat0.back(); n++)
            clock();
        return n;
    }
};

void sd_card_begins() {
    Socket s;
    // The checksums against the standard's own examples
    CHECK(SdCard::crc7(command_bits(0, 0)) == SdCard::crc7(command_bits(0, 0)) && number(command_bits(0, 0), 40, 8) == 0x95);
    CHECK(number(command_bits(17, 0), 40, 8) == 0x55 && number(command_bits(8, 0x1AA), 40, 8) == 0x87);
    CHECK(SdCard::crc16(Bits(4096, 1)) == 0x7FA1);
    CHECK(s.ask(0, 0).empty() && s.status(8, 0x1AA) == 0x1AA);
    CHECK(s.ask(17, 0).empty());                                                        // not yet
    CHECK(s.status(55, 0) == (0x0040'0000 | 0x120) && s.status(55, 0) == 0x120);        // of which it speaks once
    Bits ocr = s.ask(41, 0x40FF'8000);
    CHECK(number(ocr, 0, 8) == 0x3F && number(ocr, 8, 32) == 0x00FF'8000 && number(ocr, 40, 8) == 0xFF);
    s.now += SdCard::kStart;
    CHECK(!(s.application(41, 0x00FF'8000, 0) >> 31));  // the host does not know cards of this size
    CHECK(s.application(41, 0x40FF'8000, 0) == 0xC0FF'8000);
    CHECK(s.ask(55, 0).empty() && s.ask(3, 0).empty());
    const Bits cid = s.ask(2, 0, 136);
    CHECK(number(cid, 0, 8) == 0x3F && number(cid, 32, 40) == 0x5653'4430'30ull);  // "VSD00"
    CHECK(s.status(3, 0) >> 16 == SdCard::kAddress);
    const std::uint32_t rca = s.status(3, 0) & 0xFFFF'0000;  // another one
    CHECK(rca && rca >> 16 != SdCard::kAddress);
    CHECK(s.ask(9, 0x1234'0000).empty());
    const Bits csd = s.ask(9, rca, 136);
    CHECK(number(csd, 8, 2) == 1 && (number(csd, 8 + 58, 22) + 1) * 1024 == kSectors);
    CHECK(number(csd, 128, 7) == SdCard::crc7(Bits(csd.begin() + 8, csd.begin() + 128)));
    CHECK(s.ask(7, 0x1234'0000).empty() && s.status(7, rca) == 0x700 && s.status(13, rca) == 0x900);
    CHECK(s.ask(7, 0).empty() && s.status(13, rca) == 0x700);
    // One with a wrong checksum, and one that is no command
    Bits spoilt = command_bits(13, rca);
    spoilt[20] ^= 1;
    s.tell(spoilt);
    s.clocks(80);
    CHECK(std::count(s.cmd.begin(), s.cmd.end(), 0) == 0 && s.card.heard().spoilt == 1);
    CHECK(s.status(13, rca) == (0x0080'0000 | 0x700) && s.status(13, rca) == 0x700);
    Bits other = command_bits(13, rca);
    other[1] = 0;
    s.tell(other);
    s.clocks(80);
    CHECK(std::count(s.cmd.begin(), s.cmd.end(), 0) == 0 && s.status(13, rca) == 0x700);
    CHECK(!s.diag.stopped());
    // Without its supply it forgets, and does nothing.
    s.card.set_power(false);
    CHECK(s.ask(13, rca).empty());
    s.card.set_power(true);
    CHECK(s.ask(55, 0).empty());  // before 74 clocks
    s.clocks(80);
    CHECK(s.status(55, 0) == 0x120);
    CHECK(throws<FormatError>([&] { SdCard odd(std::make_shared<MemoryBlockDevice>(1000), s.diag); }));
}

void sd_card_reads() {
    Socket s;
    const std::uint32_t rca = s.begin();
    CHECK(s.status(17, 3) == 0x900);
    CHECK((s.status(13, rca) >> 9 & 0xF) == 5);
    const Picoseconds asked = s.now;
    CHECK(s.block() == pattern(3) && s.now - asked > SdCard::kAccess / 2);
    s.clocks(8);
    CHECK(s.status(13, rca) == 0x900);
    CHECK(s.status(18, 0) == 0x900);
    for (unsigned lba = 0; lba < 3; lba++)
        CHECK(s.block() == pattern(lba));
    CHECK((s.status(12, 0) >> 9 & 0xF) == 5 && s.status(13, rca) == 0x900);
    CHECK(s.status(17, kSectors) == 0x8000'0900 && s.status(13, rca) == 0x900);
    // Up to its end, and of what it was asked beyond that it speaks later.
    CHECK(s.status(18, kSectors - 1) == 0x900 && s.block() == Bytes(512));
    s.clocks(20);
    CHECK(s.status(12, 0) == 0x8000'0B00 && s.status(13, rca) == 0x900);
    CHECK(s.card.heard().sectors_read == 5 && !s.diag.stopped());
}

void sd_card_writes() {
    Socket s;
    const std::uint32_t rca = s.begin();
    const Bytes mine = pattern(77);
    CHECK(s.status(24, 5) == 0x900);
    CHECK(s.give(block_bits(mine)) == 0b010 && sector_of(*s.file, 5) == mine);
    CHECK(!s.dat0.back() && s.status(13, rca) == 0xE00);  // at work
    CHECK(s.until_ready() * s.period > SdCard::kProgram / 2 && s.status(13, rca) == 0x900);
    // A block that arrives wrong is not written.
    CHECK(s.status(24, 6) == 0x900);
    Bits bad = block_bits(mine);
    bad[100] ^= 1;
    CHECK(s.give(bad) == 0b101 && sector_of(*s.file, 6) == pattern(6));
    s.clocks(4);
    CHECK(s.dat0.back() && s.status(13, rca) == 0x900);
    CHECK(s.status(25, 1) == 0x900);
    for (unsigned i = 0; i < 2; i++) {
        CHECK(s.give(block_bits(pattern(50 + i))) == 0b010);
        s.until_ready();
    }
    CHECK((s.status(12, 0) >> 9 & 0xF) == 6 && s.status(13, rca) == 0x900);
    CHECK(sector_of(*s.file, 1) == pattern(50) && sector_of(*s.file, 2) == pattern(51) && sector_of(*s.file, 3) == pattern(3));
    CHECK(s.card.heard().sectors_written == 3 && !s.diag.stopped());
    CHECK(s.application(6, 2, rca) == 0 && s.diag.stopped() && s.diag.report().detail.find("four lines") != std::string::npos);
}

void adapter_wiring() {
    Diagnostics diag;
    const auto file = filled();
    const auto wrong = [&](const char* wiring, const char* why) {
        try {
            SlotAdapter a(file, diag, wiring);
        } catch (const std::invalid_argument& e) {
            return std::string(e.what()).find(why) != std::string::npos;
        }
        return false;
    };
    CHECK(wrong("CMD", "a wire is") && wrong("CLK=DATA0", "begins at") && wrong("CMD=INS", "ends at"));
    CHECK(wrong("CMD=BS cmd=DATA1", "has a wire already") && wrong("CMD~DATA0", "a diode goes") && wrong("DATA0~GND", "a diode goes"));

    constexpr std::uint8_t kBs = 16;
    SlotAdapter none(file, diag, "");
    CHECK(none.levels({}) == 0 && none.levels({0x1F, 0x15}) == 0x15);
    SlotAdapter a(file, diag);  // the card holds nothing yet: resistors only
    CHECK(a.levels({kBs, kBs}) == (kBs | 3) && a.levels({kBs, 0}) == 3);
    CHECK(a.levels({kBs | 2, kBs}) == kBs);            // through the diode
    CHECK(a.levels({kBs | 3, kBs | 1}) == (kBs | 1));  // which does nothing to a line that is driven
    SlotAdapter low(file, diag, "dat3=gnd, DATA2~DAT3");
    CHECK(low.levels({}) == 0 && low.levels({4, 4}) == 4);
}

// The lines DATA0 and DATA1 as bytes of a packet on four of them; the other two stay high.
Bytes nibbles(Bits data1, Bits data0 = {}) {
    if (data1.size() % 2)
        data1.insert(data1.begin(), 1);
    data0.insert(data0.begin(), data1.size() - data0.size(), 1);
    Bytes out(data1.size() / 2);
    for (std::size_t i = 0; i < data1.size(); i++)
        out[i / 2] = static_cast<std::uint8_t>(out[i / 2] << 4 | 0xC | data1[i] << 1 | data0[i]);
    return out;
}
void ones(Bits& bits, std::size_t n) { bits.insert(bits.end(), n, 1); }

void adapter_packets() {
    Diagnostics diag;
    SlotAdapter a(filled(), diag);
    a.set_power(true);
    Picoseconds now = 0;
    std::uint64_t clocks = 0;
    bool on = true;
    const auto go = [&](unsigned kind, bool to_card, unsigned width, unsigned patience, Bytes& data) {
        const PacketResult r = pass(a, {kind, to_card, width, patience, data}, now, 50'000);
        now += r.clocks * 50'000;
        clocks += r.clocks;
        CHECK(!on || a.card.heard().clocks == clocks);
        return r;
    };
    // Nobody says "ready": how many clocks each kind of packet takes until it gives up
    Bytes data(100, 0xFF);
    PacketResult r = go(0xD, true, 4, 22, data);
    CHECK(!r.ready && r.clocks == 8 + 200 + 4 + 4 + 23 + 2);
    r = go(0xD, true, 1, 22, data);
    CHECK(!r.ready && r.clocks == 9 + 800 + 16 + 1 + 23 + 1);
    r = go(0x2, false, 4, 6, data);
    CHECK(!r.ready && r.clocks == 8 + 2 + 7 + 1);
    r = go(0x2, false, 1, 6, data);
    CHECK(!r.ready && r.clocks == 9 + 1 + 7 + 1 && a.card.heard().commands == 0);

    // A command in the data on DATA1. Its answer goes on as the clock does, over the packets.
    const auto ask = [&](unsigned after, unsigned patience) {
        Bits line;
        ones(line, 56);
        const Bits c = command_bits(8, 0x1AA);
        line.insert(line.end(), c.begin(), c.end());
        ones(line, after);
        Bytes packet = nibbles(line);
        return go(0xD, true, 4, patience, packet);
    };
    CHECK(ask(28, 30).ready && a.card.heard().commands == 1);  // the 0xAA in it
    Bytes rest(64, 0xFF);
    CHECK(!go(0xD, true, 4, 6, rest).ready);
    CHECK(!ask(0, 6).ready);
    // What comes once the card is "ready" is the end of the answer: the byte AA, its checksum and a 1.
    Bytes in(4);
    r = go(0x2, false, 1, 30, in);
    Bits got;
    for (const std::uint8_t b : in)
        put(got, b, 8);
    const Bits last{1, 0, 0, 0, 0, 1, 0, 0, 1, 1};  // from the last bit but one of AA
    CHECK(r.ready && !r.sound && std::search(got.begin(), got.end(), last.begin() + 2, last.end()) != got.end());
    CHECK(a.card.heard().commands == 2 && !diag.stopped());
    a.set_power(on = false);
    CHECK(!ask(28, 30).ready);
}

constexpr Addr kHost = 0xE0900000;
constexpr std::uint32_t kReady = 0x1000, kTimeout = 0x0100, kChecksum = 0x0200, kFifo = 0x4000;

// The controller with the adapter in its slot, and only the controller's registers to reach it.
struct Slot {
    Scheduler scheduler;
    Bus bus;
    Diagnostics diag;
    std::shared_ptr<MemoryBlockDevice> file;
    SlotAdapter adapter;
    unsigned hz = 12'000'000, idle = 0;  // clocks before each packet, if the clock does not rest
    std::shared_ptr<Msif> host = std::make_shared<Msif>(bus, diag, scheduler, [this] { return scheduler.now(); }, [] {});

    explicit Slot(const char* wiring = SlotAdapter::kWiring, std::uint32_t sectors = kSectors) : file(filled(sectors)), adapter(file, diag, wiring) {
        bus.map_device(kHost, 0x1000, host);
        bus.set_observer(&diag);
        host->card_clock = [this] { return hz; };
        host->plug_adapter(&adapter);
        host->set_power(true);
        w(0x3C, 0x8000);
    }
    std::uint32_t r(Addr o, unsigned size = 2) {
        std::uint32_t v = 0;
        CHECK(bus.read(kHost + o, size, v));
        return v;
    }
    void w(Addr o, std::uint32_t v, unsigned size = 2) { CHECK(bus.write(kHost + o, size, v)); }
    void wait(Picoseconds time) { scheduler.advance(time); }
    void bus_of(unsigned lines, unsigned patience) { w(0x3C, 0x4020 | (lines == 1 ? 0x80 : 0) | patience); }
    std::uint32_t over() {
        scheduler.advance(scheduler.until_next_event());
        return r(0x38);
    }
    void pass_time() {
        for (unsigned i = 0; i < idle; i++)
            adapter.clock({1 << SlotAdapter::kBusState, 0}, scheduler.now());
    }
    std::uint32_t send(unsigned kind, Bytes data) {
        pass_time();
        w(0x30, kind << 12 | static_cast<unsigned>(data.size()));
        data.resize((data.size() + 7) / 8 * 8);
        for (std::size_t i = 0; i < data.size(); i += 4)
            w(0x34, rd32(data, i), 4);
        return over();
    }
    std::optional<Bytes> receive(unsigned kind, unsigned size) {
        pass_time();
        w(0x30, kind << 12 | size);
        if (!(over() & kFifo))
            return std::nullopt;
        Bytes all((size + 7) / 8 * 8);
        for (std::size_t i = 0; i < all.size(); i += 4)
            wr32(all, i, r(0x34, 4));
        r(0x38);  // its end, and that the checksum is wrong
        all.resize(size);
        return all;
    }
};

// What the firmware's driver begins with, on wires that go straight across, and on the adapter's.
void adapter_straight() {
    for (const char* wiring : {"CMD=BS DAT0=DATA0 DAT1=DATA1 DAT2=DATA2 DAT3=DATA3", SlotAdapter::kWiring}) {
        Slot s(wiring);
        s.bus_of(1, 5);
        for (unsigned i = 0; i < 5; i++) {
            CHECK((s.send(0x8, {2, 6, 0x10, 1}) & (kReady | kTimeout)) == kTimeout);
            CHECK(!s.receive(0x7, 1) && !s.receive(0x4, 6));
            CHECK((s.send(0xE, {0x25}) & (kReady | kTimeout)) == kTimeout);
        }
        const SdCard::Heard& h = s.adapter.card.heard();
        CHECK(h.clocks > 500 && h.commands == 0 && h.answers == 0 && !s.diag.stopped());
        // Without the supply a packet still takes its time, and the card has no part in it.
        const std::uint64_t clocks = h.clocks;
        const Picoseconds from = s.scheduler.now();
        s.host->set_power(false);
        CHECK((s.send(0xE, {0x25}) & (kReady | kTimeout)) == kTimeout && s.scheduler.now() - from > 3 * kMicro && h.clocks == clocks);
    }
    // One of the controller's own programs ends as with an empty slot.
    Slot s;
    s.bus_of(1, 5);
    s.w(0x02, 0);
    for (const unsigned word : {0x24A1u, 0x7001u, 0x0000u})
        s.w(0x20, word);
    s.w(0x00, 0xE0);
    s.w(0x02, 0);
    s.w(0x00, 0xE1);
    s.over();
    CHECK((s.r(0x00) & 4) && s.r(0x08) == 0x4020 && !s.diag.stopped());
}

// A driver that knows of the card on the adapter. Commands go on DATA1 in packets on four lines, blocks
// over DATA0 in packets on one. The card itself says "ready": the end of its answer to command 17 is
// eight bits in turn 0 and 1 if the command before was none it knows, and has no such bits if the
// sector does not exist. An answer waits between packets, because the clock does.
struct Driver {
    Slot& s;
    unsigned after = 0;      // clocks from a command to where "ready" is looked for: the card's own haste
    std::uint32_t rca = 0;
    unsigned guesses = 0;

    static void add(Bits& line, unsigned index, std::uint32_t argument, unsigned answer) {
        const Bits c = command_bits(index, argument);
        line.insert(line.end(), c.begin(), c.end());
        ones(line, answer ? 64 + answer + 8 : 8);
    }
    static Bits quiet() { return Bits(56, 1); }  // so long that nothing on the line before was a command
    std::uint32_t tell(const Bits& line, unsigned patience = 1) {
        s.bus_of(4, patience);
        return s.send(0xD, nibbles(line));
    }
    void stop() {  // sending, if it does
        Bits line = quiet();
        add(line, 12, 0, 48);
        tell(line);
    }
    // Command 17 as the last thing in a packet, with so many clocks after it.
    static void ask_sector(Bits& line, std::uint32_t lba, unsigned clocks) {
        add(line, 5, 0, 0);
        const Bits c = command_bits(17, lba);
        line.insert(line.end(), c.begin(), c.end());
        ones(line, clocks);
    }
    bool sector_exists(std::uint32_t lba) {
        Bits line = quiet();
        ask_sector(line, lba, after);
        const bool is = tell(line, 7) & kReady;
        stop();
        return is;
    }
    bool begin(std::uint32_t from = 1, std::uint32_t to = 0xFFFF) {
        tell(Bits(80, 1));
        Bits line = quiet();
        add(line, 0, 0, 0);
        add(line, 8, 0x1AA, 48);
        tell(line);
        // It takes a second at most, and does not mind being asked again.
        for (unsigned i = 0; i < 100; i++) {
            line = quiet();
            add(line, 55, 0, 48);
            add(line, 41, 0x40FF'8000, 48);
            tell(line);
            s.wait(10'000 * kMicro);
        }
        line = quiet();
        add(line, 2, 0, 136);
        add(line, 3, 0, 48);
        tell(line);
        // The address that it gave itself can only be guessed: the right one selects it.
        for (const unsigned clocks : {28u, 50u, 72u}) {
            line = quiet();  // it may be selected already, and nobody saw it
            add(line, 12, 0, 48);
            add(line, 7, 0, 0);
            tell(line);
            for (std::uint32_t r = from; r <= to; r++) {
                guesses++;
                line = quiet();
                add(line, 7, r << 16, 48);
                ask_sector(line, 0, clocks);
                if (tell(line, 7) & kReady) {
                    after = clocks;
                    rca = r;
                    stop();
                    return true;
                }
            }
        }
        return false;
    }
    std::uint32_t sectors() {
        std::uint32_t is = 0, is_not = 0x8000'0000;
        while (is_not - is > 1) {
            const std::uint32_t middle = is + (is_not - is) / 2;
            (sector_exists(middle) ? is : is_not) = middle;
        }
        return is + 1;
    }
    std::optional<Bytes> read(std::uint32_t lba) {
        Bits line = quiet();
        ask_sector(line, lba, after - 19);  // this packet's end and the next one's beginning take 19 clocks more
        tell(line);
        s.bus_of(1, 7);
        Bits bits;
        for (const std::uint8_t b : s.receive(0x2, 0x7FF).value_or(Bytes{}))
            put(bits, b, 8);
        const std::size_t at = static_cast<std::size_t>(std::find(bits.begin() + std::min<std::size_t>(8, bits.size()), bits.end(), 0) - bits.begin()) + 1;
        if (at + 4096 + 16 > bits.size() || number(bits, at + 4096, 16) != SdCard::crc16(Bits(bits.begin() + at, bits.begin() + at + 4096))) {
            stop();
            return std::nullopt;
        }
        Bytes out;
        for (unsigned i = 0; i < 512; i++)
            out.push_back(static_cast<std::uint8_t>(number(bits, at + 8 * i, 8)));
        return out;
    }
    bool busy() {  // DATA0 between packets
        s.bus_of(4, 1);
        return !(s.r(0x38) & 0x80);
    }
    bool write(std::uint32_t lba, const Bytes& data) {
        Bits line = quiet();
        const Bits c = command_bits(24, lba);
        line.insert(line.end(), c.begin(), c.end());
        tell(line);
        Bits block(128, 1);  // the answer is over by then
        const Bits b = block_bits(data);
        block.insert(block.end(), b.begin(), b.end());
        ones(block, 8 - block.size() % 8);
        Bytes packet;
        for (std::size_t i = 0; i < block.size(); i += 8)
            packet.push_back(static_cast<std::uint8_t>(number(block, i, 8)));
        s.bus_of(1, 1);
        s.send(0xD, packet);
        if (!busy())
            return false;  // it did not take it
        for (unsigned i = 0; i < 1000 && busy(); i++) {
            s.wait(10 * kMicro);
            s.bus_of(1, 1);
            s.send(0xD, {0xFF});
        }
        return !busy();
    }
};

void adapter_driver() {
    // Cards that are quick and slow to answer
    for (const unsigned haste : {2u, 8u, 20u, 40u, 64u}) {
        Slot s;
        s.adapter.card.answers_after = haste;
        Driver d{s};
        const bool all = haste == 8;
        CHECK(d.begin(SdCard::kAddress - (all ? 300 : 0), SdCard::kAddress));
        CHECK(d.rca == SdCard::kAddress && (!all || d.guesses == 301));
        if (all)
            CHECK(d.sectors() == kSectors);
        for (std::uint32_t lba = 0; lba < 3; lba++)
            CHECK(d.read(lba) == pattern(lba));
        const Bytes mine = pattern(99);
        CHECK(d.write(4, mine) && sector_of(*s.file, 4) == mine && d.read(4) == mine);
        CHECK(!d.write(kSectors, mine) && !d.read(kSectors));
        CHECK(d.read(5) == pattern(5) && s.adapter.card.heard().sectors_written == 1 && !s.diag.stopped());
    }
    // If the clock goes on between packets, the next one must only come soon enough.
    for (const unsigned idle : {4u, 12u, 20u}) {
        Slot s;
        s.idle = idle;
        Driver d{s};
        CHECK(d.begin(SdCard::kAddress, SdCard::kAddress) && d.after == 28);
        d.after = 19;
        CHECK(d.read(3) == pattern(3) && d.write(4, pattern(9)) && d.read(4) == pattern(9));
        s.idle = 24;
        CHECK(!d.read(3));
    }
    // Without the diode the controller never sees that the card is "ready": writing works, not reading.
    Slot s("CMD=DATA1 DAT0=DATA0");
    Driver d{s};
    CHECK(!d.begin(SdCard::kAddress, SdCard::kAddress));
    d.after = 28;
    CHECK(!d.read(0));
    CHECK(d.write(0, pattern(9)) && sector_of(*s.file, 0) == pattern(9));
}

// The same through the machine: its slot, its clocks and its processors' bus.
void adapter_in_the_machine() {
    VitaMachine m;
    CHECK(throws<std::invalid_argument>([&] { m.attach_sd_adapter(filled(), "CMD=HERE"); }) && !m.sd_adapter());
    m.attach_sd_adapter(filled());
    CHECK(m.sd_adapter() && throws<std::logic_error>([&] { m.attach_memory_stick(filled()); }));
    m.set_memory_stick(true);
    m.msif().set_power(true);
    std::uint32_t v = 0;
    CHECK(m.arm_bus.read(0xE3110F40, 4, v) && v == 1);
    CHECK(m.arm_bus.write(0xE31030B0, 4, 0x10000) && m.arm_bus.write(0xE31020B0, 4, 1));
    CHECK(m.arm_bus.write(armmap::msif + 0x3C, 2, 0x60A5) && m.arm_bus.write(armmap::msif + 0x30, 2, 0x7001));
    CHECK(m.sd_adapter()->report() == "in 34 clocks the card saw 0 commands and 0 spoilt ones, and answered 0; sectors: 0 read, 0 written");
    CHECK(m.sd_adapter()->report().empty());
    m.scheduler.advance(m.scheduler.until_next_event());
    CHECK(m.arm_bus.read(armmap::msif + 0x38, 2, v) && v == (kTimeout | 0x2000));  // DATA0 is up: that is a stick's call
    // Out of the slot it has no supply and no clock.
    m.set_memory_stick(false);
    CHECK(m.arm_bus.write(armmap::msif + 0x30, 2, 0x7001) && m.sd_adapter()->report().empty() && !m.cmep.diag.stopped());
}

}  // namespace

void register_sd_adapter_tests(std::map<std::string, std::function<void()>>& tests) {
    tests["sd_card_begins"] = sd_card_begins;
    tests["sd_card_reads"] = sd_card_reads;
    tests["sd_card_writes"] = sd_card_writes;
    tests["adapter_wiring"] = adapter_wiring;
    tests["adapter_packets"] = adapter_packets;
    tests["adapter_straight"] = adapter_straight;
    tests["adapter_driver"] = adapter_driver;
    tests["adapter_in_the_machine"] = adapter_in_the_machine;
}
